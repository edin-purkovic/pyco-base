// tests/nodes/benchmark.cpp - pyco-nodes-benchmark: what the nodes module's doors cost, on synthetic trees only.
// Headless: no window, no device, nothing read or written outside the process.
//
// The scene is the one the node tree was measured on: one root, a hundred groups under it, and entities of three nodes (an
// entity and two parts under it) spread over the groups, every node carrying the transform. It is built at three
// sizes - 1 100, 10 100 and 100 100 transform rows - or at the one `--rows N` names, and for each the benchmark
// measures the structural changes each followed by the next view, the transform sweeps, the per-node doors in a
// shuffled order, what a create, an attach, a clone and a destroy cost a node, and the two joins between an
// aspect's rows and a type's. Then the count of one tree's handles another accepts.
//
// Every measure is the median of repeated runs and is one line: the measure, the rows, the value and its unit,
// so two runs' tables compare line by line. `--quick` is a build's smoke run: the smallest size, few repeats.
//   build/release/bin/pyco-nodes-benchmark [--quick] [--rows N]   exit 0 when it ran

#include "pyco_base.h"
#include "../../pyco_base/src/ui/components/internal.h" // the nodes outline's row build, timed with no frame
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

using namespace pyco;

namespace
{
    struct settings_t
    {
        uint32_t repeats; // samples a median is taken over
        bool quick;
    };

    settings_t g_settings = {41, false};
    random_t g_random = {};

    float64_t _median(float64_t *samples, uint32_t count)
    {
        for (uint32_t sorted = 1; sorted < count; sorted++)
        {
            float64_t value = samples[sorted];
            uint32_t place = sorted;
            while (place > 0 && samples[place - 1] > value)
            {
                samples[place] = samples[place - 1];
                place--;
            }
            samples[place] = value;
        }
        return samples[count / 2];
    }

    void _line(const char *measure, uint32_t rows, float64_t value, const char *unit)
    {
        printf("%-66s %7u rows %12.2f %s\n", measure, rows, value, unit);
    }

    // ---- the scene ------------------------------------------------------------------------------------------------

    struct leaf_t
    {
        float32_t health;
        float32_t speed;
    };

    constexpr uint32_t GROUP_COUNT = 100;

    struct scene_t
    {
        nodes::tree_t tree;
        nodes::type_t group;
        nodes::type_t entity;
        nodes::type_t part;
        nodes::node_t root;
        nodes::node_t groups[GROUP_COUNT];
        nodes::node_t *entities; // each with two parts under it
        uint32_t entity_count;
    };

    void _register(nodes::tree_t *tree, scene_t *scene)
    {
        nodes::type_builder_t group_builder = nodes::begin_type(tree, "group");
        nodes::add_transform(&group_builder);
        scene->group = nodes::end_type(&group_builder);
        nodes::type_builder_t entity_builder = nodes::begin_type(tree, "entity");
        nodes::add_column(&entity_builder, "leaf", sizeof(leaf_t), alignof(leaf_t));
        nodes::add_transform(&entity_builder);
        scene->entity = nodes::end_type(&entity_builder);
        nodes::type_builder_t part_builder = nodes::begin_type(tree, "part");
        nodes::add_column(&part_builder, "leaf", sizeof(leaf_t), alignof(leaf_t));
        nodes::add_transform(&part_builder);
        scene->part = nodes::end_type(&part_builder);
    }

    float32_t _angle() { return (float32_t)(random_uint32(&g_random) % 628) * 0.01f; }

    nodes::node_t _make_entity(scene_t *scene, nodes::node_t parent)
    {
        nodes::tree_t *tree = &scene->tree;
        nodes::node_t entity = nodes::create(tree, scene->entity);
        nodes::transform_t *placed = nodes::transform(tree, entity);
        placed->position = {(float32_t)(random_uint32(&g_random) % 1000), 0.0f, (float32_t)(random_uint32(&g_random) % 1000)};
        placed->rotation = quaternion_from_axis_angle({0.0f, 1.0f, 0.0f}, _angle());
        placed->scale = {1.0f + (float32_t)(random_uint32(&g_random) % 4) * 0.25f, 1.0f, 1.5f};
        if (nodes::valid(tree, parent))
        {
            nodes::attach(tree, entity, parent);
        }
        for (uint32_t part_index = 0; part_index < 2; part_index++)
        {
            nodes::node_t part = nodes::create(tree, scene->part);
            nodes::transform_t *part_placed = nodes::transform(tree, part);
            part_placed->position = {1.0f, (float32_t)part_index, 0.0f};
            part_placed->rotation = quaternion_from_axis_angle({1.0f, 0.0f, 0.0f}, _angle());
            part_placed->scale = {0.5f, 2.0f, 1.0f};
            nodes::attach(tree, part, entity);
        }
        return entity;
    }

    void _build(scene_t *scene, uint32_t entity_count)
    {
        *scene = {};
        nodes::tree_init(&scene->tree, allocator_default());
        _register(&scene->tree, scene);
        scene->root = nodes::create(&scene->tree, scene->group);
        for (uint32_t group_index = 0; group_index < GROUP_COUNT; group_index++)
        {
            scene->groups[group_index] = nodes::create(&scene->tree, scene->group);
            nodes::attach(&scene->tree, scene->groups[group_index], scene->root);
        }
        scene->entity_count = entity_count;
        scene->entities = allocate_array<nodes::node_t>(allocator_default(), entity_count);
        for (uint32_t entity_index = 0; entity_index < entity_count; entity_index++)
        {
            scene->entities[entity_index] = _make_entity(scene, scene->groups[entity_index % GROUP_COUNT]);
        }
        nodes::update_transforms(&scene->tree);
    }

    void _release(scene_t *scene)
    {
        nodes::tree_free(&scene->tree);
        free(allocator_default(), scene->entities, (size_t)scene->entity_count * sizeof(nodes::node_t));
        *scene = {};
    }

    // ---- structural changes, each followed by the next view -----------------------------------------------------

    struct timings_t
    {
        float64_t *calls;
        float64_t *view;
    };

    void _report_change(const char *what, uint32_t rows, timings_t *timings)
    {
        char measure[96];
        snprintf(measure, sizeof(measure), "%s: the calls", what);
        _line(measure, rows, _median(timings->calls, g_settings.repeats), "us");
        snprintf(measure, sizeof(measure), "%s: the next view", what);
        _line(measure, rows, _median(timings->view, g_settings.repeats), "us");
    }

    void _structure(uint32_t entity_count)
    {
        scene_t scene;
        _build(&scene, entity_count);
        nodes::tree_t *tree = &scene.tree;
        nodes::aspect_t transform = nodes::transform_aspect(tree);
        uint32_t rows = nodes::count(tree, transform);
        uint32_t repeats = g_settings.repeats;
        allocator_t *allocator = allocator_default();
        timings_t timings = {allocate_array<float64_t>(allocator, repeats), allocate_array<float64_t>(allocator, repeats)};
        float64_t *samples = timings.calls;
        nodes::aspect_statistics_t statistics_before = nodes::aspect_statistics(tree, transform);

        // a leaf destroyed and one made in its place under the same entity
        for (uint32_t repeat = 0; repeat < repeats; repeat++)
        {
            nodes::node_t entity = scene.entities[random_uint32(&g_random) % entity_count];
            float64_t start = now();
            nodes::destroy(tree, nodes::first_child(tree, entity));
            nodes::node_t part = nodes::create(tree, scene.part);
            nodes::attach(tree, part, entity);
            float64_t after_calls = now();
            nodes::aspect_view(tree, transform);
            timings.calls[repeat] = (after_calls - start) * 1e6;
            timings.view[repeat] = (now() - after_calls) * 1e6;
            nodes::update_transforms(tree);
        }
        _report_change("a leaf replaced (destroy, create, attach)", rows, &timings);

        // an entity of three nodes destroyed and one made in its place
        for (uint32_t repeat = 0; repeat < repeats; repeat++)
        {
            uint32_t entity_index = random_uint32(&g_random) % entity_count;
            float64_t start = now();
            nodes::destroy_subtree(tree, scene.entities[entity_index]);
            scene.entities[entity_index] = _make_entity(&scene, scene.groups[entity_index % GROUP_COUNT]);
            float64_t after_calls = now();
            nodes::aspect_view(tree, transform);
            timings.calls[repeat] = (after_calls - start) * 1e6;
            timings.view[repeat] = (now() - after_calls) * 1e6;
            nodes::update_transforms(tree);
        }
        _report_change("an entity replaced (destroy_subtree, 3 creates)", rows, &timings);

        // the smallest structural change there is: a root with a transform and nothing else
        for (uint32_t repeat = 0; repeat < repeats; repeat++)
        {
            float64_t start = now();
            nodes::node_t fresh = nodes::create(tree, scene.part);
            float64_t after_calls = now();
            nodes::aspect_view(tree, transform);
            timings.calls[repeat] = (after_calls - start) * 1e6;
            timings.view[repeat] = (now() - after_calls) * 1e6;
            nodes::destroy(tree, fresh);
            nodes::aspect_view(tree, transform);
        }
        _report_change("a root created", rows, &timings);

        // a leaf destroyed alone
        for (uint32_t repeat = 0; repeat < repeats; repeat++)
        {
            nodes::node_t entity = scene.entities[random_uint32(&g_random) % entity_count];
            nodes::node_t part = nodes::create(tree, scene.part);
            nodes::attach(tree, part, entity);
            nodes::aspect_view(tree, transform);
            float64_t start = now();
            nodes::destroy(tree, part);
            float64_t after_calls = now();
            nodes::aspect_view(tree, transform);
            timings.calls[repeat] = (after_calls - start) * 1e6;
            timings.view[repeat] = (now() - after_calls) * 1e6;
        }
        _report_change("a leaf destroyed", rows, &timings);

        // a prefab of three nodes cloned from a template tree under an old parent
        scene_t templates = {};
        nodes::tree_init(&templates.tree, allocator);
        _register(&templates.tree, &templates);
        nodes::node_t prefab = _make_entity(&templates, {});
        nodes::node_t *copies = allocate_array<nodes::node_t>(allocator, repeats);
        for (uint32_t repeat = 0; repeat < repeats; repeat++)
        {
            float64_t start = now();
            copies[repeat] = nodes::clone(&templates.tree, prefab, tree, scene.groups[repeat % GROUP_COUNT]);
            float64_t after_calls = now();
            nodes::aspect_view(tree, transform);
            timings.calls[repeat] = (after_calls - start) * 1e6;
            timings.view[repeat] = (now() - after_calls) * 1e6;
        }
        _report_change("a prefab cloned in under an old parent", rows, &timings);
        for (uint32_t repeat = 0; repeat < repeats; repeat++)
        {
            nodes::destroy_subtree(tree, copies[repeat]);
        }
        free(allocator, copies, (size_t)repeats * sizeof(nodes::node_t));
        nodes::tree_free(&templates.tree);
        nodes::update_transforms(tree);
        nodes::aspect_statistics_t statistics_after = nodes::aspect_statistics(tree, transform);
        _line("the five changes above: the transform's repacks", rows, (float64_t)(statistics_after.repacks - statistics_before.repacks), "repacks");

        // a load that moves everything: each group put under a root of its own made after every row, so its rows are
        // appended again behind it - under one new root the first move would put that root first and the rest would be
        // in order - and the upkeep passes the budget: the next view's repack is the repack's own cost
        nodes::aspect_statistics_t statistics_moved = nodes::aspect_statistics(tree, transform);
        nodes::node_t pivots[GROUP_COUNT];
        for (uint32_t repeat = 0; repeat < repeats; repeat++)
        {
            for (uint32_t group_index = 0; group_index < GROUP_COUNT; group_index++)
            {
                pivots[group_index] = nodes::create(tree, scene.group);
            }
            float64_t start = now();
            for (uint32_t group_index = 0; group_index < GROUP_COUNT; group_index++)
            {
                nodes::attach(tree, scene.groups[group_index], pivots[group_index]);
            }
            float64_t after_calls = now();
            nodes::aspect_view(tree, transform);
            timings.calls[repeat] = (after_calls - start) * 1e6;
            timings.view[repeat] = (now() - after_calls) * 1e6;
            for (uint32_t group_index = 0; group_index < GROUP_COUNT; group_index++) // back where they were, untimed
            {
                nodes::attach(tree, scene.groups[group_index], scene.root);
                nodes::destroy(tree, pivots[group_index]);
            }
            nodes::aspect_view(tree, transform);
        }
        _report_change("every group moved under a new root of its own", rows, &timings);
        _line("every group moved: the transform's repacks a move", rows, (float64_t)(nodes::aspect_statistics(tree, transform).repacks - statistics_moved.repacks) / repeats, "repacks");
        nodes::update_transforms(tree);

        // ---- the sweeps
        for (uint32_t repeat = 0; repeat < repeats; repeat++)
        {
            float64_t start = now();
            nodes::update_transforms(tree);
            samples[repeat] = (now() - start) * 1e6;
        }
        _line("update_transforms, nothing changed", rows, _median(samples, repeats), "us");
        // the same a call, over a thousand in a row: one call is under the clock's tick once it returns at once
        for (uint32_t repeat = 0; repeat < repeats; repeat++)
        {
            float64_t start = now();
            for (uint32_t call = 0; call < 1000; call++)
            {
                nodes::update_transforms(tree);
            }
            samples[repeat] = (now() - start) * 1e9 / 1000.0;
        }
        _line("update_transforms, nothing changed, a call of a thousand", rows, _median(samples, repeats), "ns");

        for (uint32_t repeat = 0; repeat < repeats; repeat++)
        {
            for (uint32_t moved = 0; moved < entity_count / 100 + 1; moved++)
            {
                nodes::transform(tree, scene.entities[random_uint32(&g_random) % entity_count])->position.x += 1.0f;
            }
            float64_t start = now();
            nodes::update_transforms(tree);
            samples[repeat] = (now() - start) * 1e6;
        }
        _line("update_transforms, a hundredth of the entities moved", rows, _median(samples, repeats), "us");

        for (uint32_t repeat = 0; repeat < repeats; repeat++)
        {
            nodes::aspect_view_t view = nodes::aspect_view(tree, transform);
            for (uint32_t row = 0; row < view.count; row++)
            {
                nodes::transform(tree, view.handles[row])->position.y += 0.25f;
            }
            float64_t start = now();
            nodes::update_transforms(tree);
            samples[repeat] = (now() - start) * 1e6;
        }
        float64_t all_moved = _median(samples, repeats);
        _line("update_transforms, every node moved", rows, all_moved, "us");
        _line("update_transforms, every node moved, a row", rows, all_moved * 1000.0 / rows, "ns");

        // ---- the per-node doors, the parts' handles in a shuffled order
        uint32_t handle_count = nodes::count(tree, scene.part);
        nodes::node_t *shuffled = allocate_array<nodes::node_t>(allocator, handle_count);
        memcpy(shuffled, nodes::view(tree, scene.part).handles, (size_t)handle_count * sizeof(nodes::node_t));
        for (uint32_t index = handle_count - 1; index > 0; index--)
        {
            uint32_t other = random_uint32(&g_random) % (index + 1);
            nodes::node_t swapped = shuffled[index];
            shuffled[index] = shuffled[other];
            shuffled[other] = swapped;
        }
        uint32_t door_repeats = g_settings.quick ? 3 : 9;
        float64_t door_samples[4][9];
        float64_t sum = 0.0;
        for (uint32_t repeat = 0; repeat < door_repeats; repeat++)
        {
            float64_t start = now();
            for (uint32_t index = 0; index < handle_count; index++)
            {
                sum += ((const leaf_t *)nodes::data_const(tree, shuffled[index]))->health;
            }
            float64_t after_data_const = now();
            for (uint32_t index = 0; index < handle_count; index++)
            {
                ((leaf_t *)nodes::data(tree, shuffled[index]))->health += 1.0f;
            }
            float64_t after_data = now();
            for (uint32_t index = 0; index < handle_count; index++)
            {
                sum += nodes::world_matrix(tree, shuffled[index])->elements[12];
            }
            float64_t after_world = now();
            for (uint32_t index = 0; index < handle_count; index++)
            {
                nodes::transform(tree, shuffled[index])->position.x += 0.5f;
            }
            float64_t after_transform = now();
            door_samples[0][repeat] = (after_data_const - start) * 1e9 / handle_count;
            door_samples[1][repeat] = (after_data - after_data_const) * 1e9 / handle_count;
            door_samples[2][repeat] = (after_world - after_data) * 1e9 / handle_count;
            door_samples[3][repeat] = (after_transform - after_world) * 1e9 / handle_count;
        }
        _line("a node, shuffled: data_const", rows, _median(door_samples[0], door_repeats), "ns");
        _line("a node, shuffled: data", rows, _median(door_samples[1], door_repeats), "ns");
        _line("a node, shuffled: world_matrix", rows, _median(door_samples[2], door_repeats), "ns");
        _line("a node, shuffled: transform", rows, _median(door_samples[3], door_repeats), "ns");
        if (sum == 12345.678)
        {
            printf("(the sum is printed so no loop above is optimised away)\n");
        }
        free(allocator, shuffled, (size_t)handle_count * sizeof(nodes::node_t));
        free(allocator, timings.calls, (size_t)repeats * sizeof(float64_t));
        free(allocator, timings.view, (size_t)repeats * sizeof(float64_t));
        _release(&scene);
    }

    // ---- what a create, an attach, a clone and a destroy cost a node ----------------------------------------------

    void _throughput(uint32_t count, bool with_transform)
    {
        allocator_t *allocator = allocator_default();
        uint32_t repeats = g_settings.quick ? 3 : 7;
        float64_t samples[4][7];
        float64_t view_samples[7];
        uint32_t repacks = 0;
        nodes::node_t *made = allocate_array<nodes::node_t>(allocator, count);
        for (uint32_t repeat = 0; repeat < repeats; repeat++)
        {
            nodes::tree_t tree;
            nodes::tree_init(&tree, allocator);
            nodes::type_builder_t builder = nodes::begin_type(&tree, "thing");
            nodes::add_column(&builder, "leaf", sizeof(leaf_t), alignof(leaf_t));
            nodes::add_column(&builder, "more", 48, 8);
            if (with_transform)
            {
                nodes::add_transform(&builder);
            }
            nodes::type_t thing = nodes::end_type(&builder);
            nodes::node_t root = nodes::create(&tree, thing);
            float64_t start = now();
            for (uint32_t index = 0; index < count; index++)
            {
                made[index] = nodes::create(&tree, thing);
            }
            float64_t created = now();
            for (uint32_t index = 0; index < count; index++)
            {
                nodes::attach(&tree, made[index], root);
            }
            float64_t attached = now();
            if (with_transform) // the view after them: in order, so nothing to repack
            {
                nodes::aspect_view(&tree, nodes::transform_aspect(&tree));
                view_samples[repeat] = (now() - attached) * 1e6;
                repacks += nodes::aspect_statistics(&tree, nodes::transform_aspect(&tree)).repacks;
                attached = now();
            }
            nodes::node_t copy = nodes::clone(&tree, root, {});
            float64_t cloned = now();
            PYCO_UNUSED(copy); // what it is is not asked: the clone is the measure
            for (uint32_t index = 0; index < count; index++)
            {
                nodes::destroy(&tree, made[index]);
            }
            float64_t destroyed = now();
            samples[0][repeat] = (created - start) * 1e9 / count;
            samples[1][repeat] = (attached - created) * 1e9 / count;
            samples[2][repeat] = (cloned - attached) * 1e9 / count;
            samples[3][repeat] = (destroyed - cloned) * 1e9 / count;
            nodes::tree_free(&tree);
        }
        free(allocator, made, (size_t)count * sizeof(nodes::node_t));
        const char *kind = with_transform ? "a node with a transform" : "a node of two columns";
        const char *doors[4] = {"create", "attach", "clone", "destroy"};
        for (uint32_t door = 0; door < 4; door++)
        {
            char measure[96];
            snprintf(measure, sizeof(measure), "%s: %s", kind, doors[door]);
            _line(measure, count, _median(samples[door], repeats), "ns");
        }
        if (with_transform)
        {
            _line("a node with a transform: the view after the attaches", count, _median(view_samples, repeats), "us");
            _line("a node with a transform: the attaches' repacks a run", count, (float64_t)repacks / repeats, "repacks");
        }
    }

    // ---- a clone's cost against the types registered: it must not grow with them ------------------

    void _clone_with_types(uint32_t extra_types)
    {
        allocator_t *allocator = allocator_default();
        nodes::tree_t trees[2]; // the scene, and the templates
        scene_t scenes[2];
        for (uint32_t which = 0; which < 2; which++)
        {
            scenes[which] = {};
            nodes::tree_init(&trees[which], allocator);
            for (uint32_t extra = 0; extra < extra_types; extra++) // registered first, so every type index is past them
            {
                char name[32];
                snprintf(name, sizeof(name), "extra %u", extra);
                nodes::register_type(&trees[which], name, sizeof(uint32_t), alignof(uint32_t));
            }
            scenes[which].tree = trees[which];
            _register(&scenes[which].tree, &scenes[which]);
            trees[which] = scenes[which].tree;
        }
        scenes[1].tree = trees[1];
        nodes::node_t prefab = _make_entity(&scenes[1], {});
        scenes[0].tree = trees[0];
        nodes::node_t holder = nodes::create(&trees[0], scenes[0].group);
        nodes::node_t entity = _make_entity(&scenes[0], holder);
        uint32_t repeats = g_settings.quick ? 5 : 41;
        constexpr uint32_t CLONES = 100;
        float64_t *across = allocate_array<float64_t>(allocator, repeats);
        float64_t *within = allocate_array<float64_t>(allocator, repeats);
        nodes::node_t copies[CLONES];
        for (uint32_t repeat = 0; repeat < repeats; repeat++)
        {
            float64_t start = now();
            for (uint32_t clone_index = 0; clone_index < CLONES; clone_index++)
            {
                copies[clone_index] = nodes::clone(&trees[1], prefab, &trees[0], holder);
            }
            across[repeat] = (now() - start) * 1e9 / CLONES;
            for (uint32_t clone_index = 0; clone_index < CLONES; clone_index++)
            {
                nodes::destroy_subtree(&trees[0], copies[clone_index]);
            }
            start = now();
            for (uint32_t clone_index = 0; clone_index < CLONES; clone_index++)
            {
                copies[clone_index] = nodes::clone(&trees[0], entity, holder);
            }
            within[repeat] = (now() - start) * 1e9 / CLONES;
            for (uint32_t clone_index = 0; clone_index < CLONES; clone_index++)
            {
                nodes::destroy_subtree(&trees[0], copies[clone_index]);
            }
        }
        char measure[96];
        snprintf(measure, sizeof(measure), "a prefab of 3 cloned in from a template tree, %u more types", extra_types);
        _line(measure, 3, _median(across, repeats), "ns");
        snprintf(measure, sizeof(measure), "an entity of 3 cloned in its own tree, %u more types", extra_types);
        _line(measure, 3, _median(within, repeats), "ns");
        free(allocator, across, (size_t)repeats * sizeof(float64_t));
        free(allocator, within, (size_t)repeats * sizeof(float64_t));
        nodes::tree_free(&trees[0]);
        nodes::tree_free(&trees[1]);
    }

    // ---- the joins between an aspect's rows and a type's ----------------------------------------------------------

    struct body_t
    {
        vector2_t position;
        vector2_t velocity;
        float32_t radius;
        uint32_t team; // what tells an enemy's row from a bullet's in the aspect, where the tree says nothing of it
    };

    struct enemy_t
    {
        float32_t health;
        float32_t speed;
        float32_t damage;
        uint32_t rank;
        float32_t padding[4];
    };

    constexpr uint32_t TEAM_ENEMY = 1;

    void _joins(uint32_t enemy_count)
    {
        allocator_t *allocator = allocator_default();
        nodes::tree_t tree;
        nodes::tree_init(&tree, allocator);
        nodes::aspect_builder_t body_builder = nodes::begin_aspect(&tree, "body");
        nodes::column_t body_column = nodes::add_column(&body_builder, "body", sizeof(body_t), alignof(body_t));
        nodes::aspect_t body = nodes::end_aspect(&body_builder);
        nodes::type_builder_t enemy_builder = nodes::begin_type(&tree, "enemy");
        nodes::add_column(&enemy_builder, "enemy", sizeof(enemy_t), alignof(enemy_t));
        nodes::add_aspect(&enemy_builder, body);
        nodes::type_t enemy = nodes::end_type(&enemy_builder);
        nodes::type_builder_t bullet_builder = nodes::begin_type(&tree, "bullet");
        nodes::add_column(&bullet_builder, "bullet", sizeof(float32_t), alignof(float32_t));
        nodes::add_aspect(&bullet_builder, body);
        nodes::type_t bullet = nodes::end_type(&bullet_builder);

        // enemies and bullets made interleaved, then as many made again in place of random ones, so the aspect's rows
        // and the type's are in the unrelated orders a running game has them in
        uint32_t total = enemy_count + enemy_count / 4;
        nodes::node_t *all = allocate_array<nodes::node_t>(allocator, total);
        for (uint32_t index = 0; index < total; index++)
        {
            all[index] = nodes::create(&tree, index % 5 != 4 ? enemy : bullet);
        }
        for (uint32_t churn = 0; churn < total; churn++)
        {
            uint32_t index = random_uint32(&g_random) % total;
            nodes::destroy(&tree, all[index]);
            all[index] = nodes::create(&tree, index % 5 != 4 ? enemy : bullet);
        }
        for (uint32_t index = 0; index < total; index++)
        {
            body_t *one = (body_t *)nodes::aspect_field(&tree, all[index], body, body_column);
            one->position = {(float32_t)(random_uint32(&g_random) % 2000), (float32_t)(random_uint32(&g_random) % 2000)};
            one->radius = 6.0f;
            one->team = index % 5 != 4 ? TEAM_ENEMY : 2u;
            if (index % 5 != 4)
            {
                ((enemy_t *)nodes::data(&tree, all[index]))->speed = 40.0f + (float32_t)(random_uint32(&g_random) % 40);
            }
        }

        nodes::aspect_view_t bodies = nodes::aspect_view(&tree, body);
        body_t *rows = (body_t *)bodies.columns[body_column.index - 1];
        nodes::view_t enemies = nodes::view(&tree, enemy);
        const enemy_t *enemy_rows = (const enemy_t *)enemies.data;

        // the floor: row maps built here, both ways, which is what a join the tree kept would cost to read
        uint32_t slot_capacity = 0;
        for (uint32_t row = 0; row < bodies.count; row++)
        {
            uint32_t slot = handle_index(bodies.handles[row].handle);
            slot_capacity = slot >= slot_capacity ? slot + 1 : slot_capacity;
        }
        uint32_t *type_row_of_slot = allocate_array<uint32_t>(allocator, slot_capacity);
        for (uint32_t row = 0; row < enemies.count; row++)
        {
            type_row_of_slot[handle_index(enemies.handles[row].handle)] = row;
        }
        uint32_t *type_rows = allocate_array<uint32_t>(allocator, bodies.count);
        for (uint32_t row = 0; row < bodies.count; row++)
        {
            type_rows[row] = rows[row].team == TEAM_ENEMY ? type_row_of_slot[handle_index(bodies.handles[row].handle)] : 0u;
        }
        uint32_t *body_rows = allocate_array<uint32_t>(allocator, enemies.count);
        for (uint32_t row = 0; row < enemies.count; row++)
        {
            body_rows[row] = nodes::aspect_row(&tree, enemies.handles[row], body);
        }

        uint32_t repeats = g_settings.repeats;
        float64_t *samples = allocate_array<float64_t>(allocator, repeats);
        vector2_t player = {1000.0f, 1000.0f};
        float64_t sum = 0.0;

        for (uint32_t repeat = 0; repeat < repeats; repeat++)
        {
            float64_t start = now();
            for (uint32_t row = 0; row < bodies.count; row++)
            {
                if (rows[row].team != TEAM_ENEMY)
                {
                    continue;
                }
                const enemy_t *one = (const enemy_t *)nodes::data_const(&tree, bodies.handles[row]);
                vector2_t toward = {player.x - rows[row].position.x, player.y - rows[row].position.y};
                float32_t length = sqrtf(toward.x * toward.x + toward.y * toward.y) + 0.001f;
                rows[row].velocity = {toward.x / length * one->speed, toward.y / length * one->speed};
            }
            samples[repeat] = (now() - start) * 1e9 / enemies.count;
        }
        _line("join, aspect row to type row: data_const(handles[row])", enemies.count, _median(samples, repeats), "ns");

        for (uint32_t repeat = 0; repeat < repeats; repeat++)
        {
            float64_t start = now();
            for (uint32_t row = 0; row < bodies.count; row++)
            {
                if (rows[row].team != TEAM_ENEMY)
                {
                    continue;
                }
                const enemy_t *one = &enemy_rows[type_rows[row]];
                vector2_t toward = {player.x - rows[row].position.x, player.y - rows[row].position.y};
                float32_t length = sqrtf(toward.x * toward.x + toward.y * toward.y) + 0.001f;
                rows[row].velocity = {toward.x / length * one->speed, toward.y / length * one->speed};
            }
            samples[repeat] = (now() - start) * 1e9 / enemies.count;
        }
        _line("join, aspect row to type row: a row map", enemies.count, _median(samples, repeats), "ns");

        for (uint32_t repeat = 0; repeat < repeats; repeat++)
        {
            float64_t start = now();
            for (uint32_t row = 0; row < bodies.count; row++)
            {
                if (bodies.owner_types[row].index != enemy.index)
                {
                    continue;
                }
                const enemy_t *one = &enemy_rows[bodies.owner_rows[row]];
                vector2_t toward = {player.x - rows[row].position.x, player.y - rows[row].position.y};
                float32_t length = sqrtf(toward.x * toward.x + toward.y * toward.y) + 0.001f;
                rows[row].velocity = {toward.x / length * one->speed, toward.y / length * one->speed};
            }
            samples[repeat] = (now() - start) * 1e9 / enemies.count;
        }
        _line("join, aspect row to type row: the tree's owner_types and owner_rows", enemies.count, _median(samples, repeats), "ns");

        for (uint32_t repeat = 0; repeat < repeats; repeat++)
        {
            float64_t start = now();
            for (uint32_t row = 0; row < enemies.count; row++)
            {
                const body_t *one = (const body_t *)nodes::aspect_field_const(&tree, enemies.handles[row], body, body_column);
                sum += one->position.x * enemy_rows[row].speed;
            }
            samples[repeat] = (now() - start) * 1e9 / enemies.count;
        }
        _line("join, type row to aspect row: aspect_field_const", enemies.count, _median(samples, repeats), "ns");

        for (uint32_t repeat = 0; repeat < repeats; repeat++)
        {
            float64_t start = now();
            for (uint32_t row = 0; row < enemies.count; row++)
            {
                const body_t *one = &rows[body_rows[row]];
                sum += one->position.x * enemy_rows[row].speed;
            }
            samples[repeat] = (now() - start) * 1e9 / enemies.count;
        }
        _line("join, type row to aspect row: a row map", enemies.count, _median(samples, repeats), "ns");

        const uint32_t *tree_body_rows = nodes::aspect_rows(&tree, enemy, body);
        for (uint32_t repeat = 0; repeat < repeats; repeat++)
        {
            float64_t start = now();
            for (uint32_t row = 0; row < enemies.count; row++)
            {
                const body_t *one = &rows[tree_body_rows[row]];
                sum += one->position.x * enemy_rows[row].speed;
            }
            samples[repeat] = (now() - start) * 1e9 / enemies.count;
        }
        _line("join, type row to aspect row: the tree's aspect_rows", enemies.count, _median(samples, repeats), "ns");
        if (sum == 12345.678)
        {
            printf("(the sum is printed so no loop above is optimised away)\n");
        }

        free(allocator, samples, (size_t)repeats * sizeof(float64_t));
        free(allocator, type_row_of_slot, (size_t)slot_capacity * sizeof(uint32_t));
        free(allocator, type_rows, (size_t)bodies.count * sizeof(uint32_t));
        free(allocator, body_rows, (size_t)enemies.count * sizeof(uint32_t));
        free(allocator, all, (size_t)total * sizeof(nodes::node_t));
        nodes::tree_free(&tree);
    }

    // ---- a handle of one tree asked of another ----------------------------------------------------------------------

    void _wrong_tree()
    {
        constexpr uint32_t COUNT = 1000;
        nodes::tree_t first;
        nodes::tree_t second;
        nodes::tree_init(&first, allocator_default());
        nodes::tree_init(&second, allocator_default());
        nodes::type_t first_type = nodes::register_type(&first, "thing", sizeof(uint32_t), alignof(uint32_t));
        nodes::type_t second_type = nodes::register_type(&second, "other", sizeof(uint64_t), alignof(uint64_t));
        nodes::node_t made[COUNT];
        for (uint32_t index = 0; index < COUNT; index++)
        {
            made[index] = nodes::create(&first, first_type);
            nodes::create(&second, second_type);
        }
        uint32_t accepted = 0;
        for (uint32_t index = 0; index < COUNT; index++)
        {
            accepted += nodes::valid(&second, made[index]) ? 1 : 0;
        }
        _line("handles of one tree another of the same size accepts", COUNT, (float64_t)accepted, "of 1000");
        nodes::tree_free(&first);
        nodes::tree_free(&second);
    }
} // namespace

namespace
{
    // An upward reparent: an entity of three, made before the group it goes under, attached there -
    // its row is after its new parent's no longer, so the transform's parent_first order appends it again with its
    // parts. A hundred between two views, each median a node's attach.
    void _reparent_upward()
    {
        allocator_t *allocator = allocator_default();
        constexpr uint32_t COUNT = 100;
        uint32_t repeats = g_settings.quick ? 5 : 41;
        float64_t *samples = allocate_array<float64_t>(allocator, repeats);
        uint32_t repacks = 0;
        for (uint32_t repeat = 0; repeat < repeats; repeat++)
        {
            scene_t scene = {};
            nodes::tree_init(&scene.tree, allocator);
            _register(&scene.tree, &scene);
            nodes::node_t entities[COUNT];
            nodes::node_t groups[COUNT];
            for (uint32_t index = 0; index < COUNT; index++)
            {
                entities[index] = _make_entity(&scene, {});
            }
            for (uint32_t index = 0; index < COUNT; index++)
            {
                groups[index] = nodes::create(&scene.tree, scene.group);
            }
            nodes::aspect_t aspect = nodes::transform_aspect(&scene.tree);
            nodes::aspect_view(&scene.tree, aspect); // in order, the upkeep given back
            uint32_t repacks_before = nodes::aspect_statistics(&scene.tree, aspect).repacks;
            // ten between two views, so each attach is a repair in place and the budget never marks the aspect - the
            // views are not timed
            float64_t spent = 0.0;
            for (uint32_t block = 0; block < COUNT; block += 10)
            {
                float64_t start = now();
                for (uint32_t index = block; index < block + 10; index++)
                {
                    nodes::attach(&scene.tree, entities[index], groups[index]);
                }
                spent += now() - start;
                nodes::aspect_view(&scene.tree, aspect);
            }
            samples[repeat] = spent * 1e9 / COUNT;
            nodes::aspect_view(&scene.tree, aspect);
            repacks += nodes::aspect_statistics(&scene.tree, aspect).repacks - repacks_before;
            nodes::tree_free(&scene.tree);
        }
        _line("an entity of 3 attached under a group made after it: attach", COUNT * 4, _median(samples, repeats), "ns");
        _line("an entity of 3 attached under a group made after it: repacks a run", COUNT * 4, (float64_t)repacks / repeats, "repacks");
        free(allocator, samples, (size_t)repeats * sizeof(float64_t));
    }

    // The outline's rows: built from a tree of `roots` roots over three types, a third of them named,
    // with no filter - what nodes_outline builds a frame before the tree view - and with one type kept.
    void _outline_rows(uint32_t roots)
    {
        allocator_t *allocator = allocator_default();
        nodes::tree_t tree;
        nodes::tree_init(&tree, allocator);
        nodes::type_t types[3] = {
            nodes::register_type(&tree, "marker", sizeof(uint32_t), alignof(uint32_t)),
            nodes::register_type(&tree, "light", sizeof(uint32_t), alignof(uint32_t)),
            nodes::register_type(&tree, "camera", sizeof(uint32_t), alignof(uint32_t)),
        };
        for (uint32_t root = 0; root < roots; root++)
        {
            nodes::node_t node = nodes::create(&tree, types[root % 3]);
            if (root % 3 == 0)
            {
                char name[32];
                snprintf(name, sizeof(name), "Node %u", root);
                nodes::set_name(&tree, node, name);
            }
        }
        ui::nodes_outline_t outline = {};
        uint32_t repeats = g_settings.quick ? 3 : 11;
        float64_t *whole = allocate_array<float64_t>(allocator, repeats);
        float64_t *kept = allocate_array<float64_t>(allocator, repeats);
        uint32_t rows = 0;
        for (uint32_t repeat = 0; repeat < repeats; repeat++)
        {
            float64_t start = now();
            rows = ui::_nodes_outline_build(&tree, &outline, {});
            whole[repeat] = (now() - start) * 1e3;
            start = now();
            ui::_nodes_outline_build(&tree, &outline, {.type = types[1]});
            kept[repeat] = (now() - start) * 1e3;
        }
        if (rows != roots)
        {
            printf("pyco-nodes-benchmark: the outline built %u rows of %u roots\n", rows, roots);
        }
        _line("the outline's rows, built: every root, no filter", roots, _median(whole, repeats), "ms");
        _line("the outline's rows, built: one type of three kept", roots, _median(kept, repeats), "ms");
        free(allocator, whole, (size_t)repeats * sizeof(float64_t));
        free(allocator, kept, (size_t)repeats * sizeof(float64_t));
        ui::clear_nodes_outline(&outline);
        nodes::tree_free(&tree);
    }
} // namespace

int main(int argument_count, char **arguments)
{
    uint32_t only_rows = 0;
    for (int32_t argument = 1; argument < argument_count; argument++)
    {
        if (strcmp(arguments[argument], "--quick") == 0)
        {
            g_settings = {5, true};
        }
        else if (strcmp(arguments[argument], "--rows") == 0 && argument + 1 < argument_count)
        {
            only_rows = (uint32_t)strtoul(arguments[++argument], nullptr, 10);
        }
        else
        {
            printf("pyco-nodes-benchmark: unknown argument '%s'; the flags are --quick and --rows N\n", arguments[argument]);
            return 2;
        }
    }
    random_seed(&g_random, 109);
    // the scene's transform rows are one root, a hundred groups and three an entity
    uint32_t sizes[3] = {1100, 10100, 100100};
    uint32_t size_count = 3;
    if (only_rows != 0)
    {
        sizes[0] = only_rows < 1 + GROUP_COUNT + 3 ? 1 + GROUP_COUNT + 3 : only_rows;
        size_count = 1;
    }
    else if (g_settings.quick)
    {
        size_count = 1;
    }
    printf("pyco-nodes-benchmark: medians of %u repeats; node_t %zu bytes, column_t %zu, aspect_view_t %zu\n", g_settings.repeats, sizeof(nodes::node_t), sizeof(nodes::column_t), sizeof(nodes::aspect_view_t));
    _wrong_tree();
    _clone_with_types(0);
    _clone_with_types(200);
    _reparent_upward();
    for (uint32_t size = 0; size < size_count; size++)
    {
        uint32_t entity_count = (sizes[size] - 1 - GROUP_COUNT) / 3;
        printf("\n");
        _structure(entity_count);
        _throughput(sizes[size], false);
        _throughput(sizes[size], true);
        _joins(sizes[size]);
        _outline_rows(sizes[size]);
    }
    return 0;
}
