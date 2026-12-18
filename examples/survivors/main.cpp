// survivors - a small, complete Vampire Survivors clone on the node tree: the
// consumer that proves `nodes::tree_t`, and the workload the node prototype was benchmarked on in
// an earlier engine, now inside a real game frame with `graphics`, `jobs`, `audio` and `ui::game` around
// it. The first example that is a whole game.
//
//   survivors                                  play: WASD or the left stick moves, the weapons fire by themselves -
//                                              the thrown daggers where the pointer or the right stick says and
//                                              everything else at the nearest enemy; P or start pauses, and
//                                              so does going behind another window, until Resume; I opens the
//                                              node panel over the live tree - its outline and the chosen node's
//                                              properties - and the clock stands while it is up
//   survivors --seed N                         the run is deterministic under a seed at a fixed step
//   survivors --time <seconds>                 simulate to that clock before the first frame is drawn
//   survivors --screenshot out.png --frames N  save after N frames and quit
//   survivors --open levelup|gameover|pause    stage a dialog, which a headless run cannot reach by playing
//   survivors --upgrade <name>                 take that upgrade before the first frame, by name and repeatable
//                                              (`--upgrade dagger --upgrade dagger --upgrade circling`): the only
//                                              way to look at a build without playing to it
//   survivors --selftest                       drive the whole game headlessly; exit 0 on pass
//   survivors --benchmark --enemies N --frames M   the systems' cost at N enemies, printed
//   survivors --width N --height N --inspect --close-after N --track-memory
//
// **The tree is the game's model, and the shapes are chosen to exercise it.** Types: the arena,
// a chunk of ground and its tiles, the player, the enemies, a bullet, a gem, the two weapons and
// the blades of the second, and the spawner. Composition is nesting: the weapons are **children
// of the player**, a level-up **attaches a new weapon node**, and the blades are children of the
// orbit weapon - which is what `clone` is for when the blade count goes up. Two aspects the
// example registers and the library does not: `body` (position, velocity, radius) on
// everything on the field, so the spatial grid and the separation sweep one compacted column
// across every type - what a row is, is its node's type, and an enemy's own row is one index
// away, through the view's joins; and `sprite`, what the renderer sweeps and nothing else. The
// posed things - the ground, the orbit and its blades - carry the library's transform in the plane
// (`add_transform2`), an **ordered** aspect: a blade's world position follows the orbit which
// follows the player, and only the sprites of what moved are written after the update. The chase and the separation run on `jobs::parallel_for`
// over the body view, each writing its own row's velocity, which is the tsan-checked shape from
// the tests inside a frame. A death is `destroy_later` from inside the sweep and one `flush` at
// the end of the frame. The enemy kinds, the boss and the weapons are a **template tree** built at
// startup, and a spawn is `clone` from the template into the live tree - the instancing primitive
// doing what it is for. The pacing is one node, the spawner, whose column is the cursor over the
// clock: a trickle, a wave on every half minute and a boss on every second minute. And the ground **streams**: the arena is a grid of chunks, each a subtree under
// a chunk root; a chunk entering the view ring is built on a worker into a scratch tree of its own
// and cloned into the live tree on the main thread at the frame boundary, and one that leaves is
// destroyed later. A chunk is a subtree, its root is its tag, its root's transform is its placement.
//
// **A weapon is a node and an upgrade is an edge.** The pistol, the orbit of blades and the dagger
// thrower are children of the player, cloned in from the template tree the first time a level-up
// asks for them, and what the level-up offers is a small *tree* rather than a list: a weapon stands
// on its own, and its modifiers - sharper blades, a faster orbit, honed daggers, quicker hands, one
// more enemy to go through, and the two ways of throwing a volley - are offered only once the
// weapon they belong to is owned (`upgrade_info_t::needs`), with the two throws excluding each
// other (`excludes`), because they are a choice and not a stack. That is the whole of the build
// system: a table, two edges and a switch, with no state anywhere but the weapon nodes themselves.
//
// Every sprite is one instance of one quad through `shaders/survivors.psl`, appended once a frame
// from the sprite view (`graphics::append`, one `draw_indexed` per sheet with an instance count -
// the `many_draws` shape). World units are source pixels at an integer zoom, so texels stay
// square. The HUD is `ui::game` in its own pass after `end_pass`, unskinned - the flat defaults.

#include "pyco_base.h"
#include "pyco_sdl.h" // --selftest: pushed key events, so the level-up dialog is driven down the real path
#include "survivors_shader.h"
#include <stddef.h> // offsetof: the members its columns say they hold
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>
#include <ctype.h>

using namespace pyco;

// ---- the world's constants -------------------------------------------------------------------
constexpr float32_t FIXED_STEP = 1.0f / 60.0f;
constexpr float32_t ZOOM = 3.0f;     // screen pixels per world unit, an integer
constexpr float32_t TILE = 16.0f;    // a ground tile, world units
constexpr uint32_t CHUNK_TILES = 12; // a chunk is CHUNK_TILES x CHUNK_TILES tiles
constexpr float32_t CHUNK_SIZE = TILE * (float32_t)CHUNK_TILES;
constexpr int32_t CHUNK_RING = 2;            // chunks kept alive around the player's, per axis
constexpr float32_t GRID_CELL = 32.0f;       // the spatial grid's cell, world units
constexpr uint32_t GRID_CELLS = 96;          // per axis, centred on the player: 3072 world units across
constexpr float32_t SPAWN_RADIUS = 330.0f;   // just outside the view
constexpr float32_t DESPAWN_RADIUS = 620.0f; // an enemy that fell this far behind is recycled
constexpr float32_t WIN_SECONDS = 900.0f;    // fifteen minutes: the final boss arrives; the win is killing it
constexpr uint32_t MAXIMUM_ENEMIES = 3000;   // the cap the spawner respects
// The ramp is three channels multiplied together - how often one arrives, how many a wave brings
// and how much health each carries - so a number that looks like a tenth more is a third more
// pressure by the end. What it has to stay under is what the player can *make*: the arriving
// health a second against the damage a second a build of that minute does.
//
// The **count** is what makes a person move, and the health is what makes a kill take time - so
// the trickle's rate accelerates rather than climbing in a line. A build that has been fed for
// twelve minutes kills faster than any straight line of arrivals can keep up with, and the end of
// a run where you can stand still and let the gun work is a run that has stopped being played:
// 2 a second at minute 2, 8 at seven, 22 at fourteen, against a straight climb's 5 and 9.
constexpr float32_t TRICKLE_START = 0.85f; // seconds between trickle spawns at the start...
constexpr float32_t TRICKLE_CLIMB = 0.45f; // ...over (1 + minutes * this + minutes squared * the next)...
constexpr float32_t TRICKLE_ACCEL = 0.06f;
constexpr float32_t TRICKLE_FLOOR = 0.03f;  // ...and never under this
constexpr float32_t WAVE_INTERVAL = 30.0f;  // a wave on every half minute of the clock
constexpr uint32_t WAVE_BASE = 10;          // the first wave's size, and what every later one adds to
constexpr uint32_t WAVE_GROWTH = 6;         // enemies more per wave than the wave before - with the base
                                            // above, the first two waves are what they always were
constexpr float32_t WAVE_SPREAD = 1.2f;     // radians: a wave arrives as a crescent from one direction
constexpr uint32_t WAVE_ARC_EVERY = 6;      // one crescent more, from another direction, every this many waves
constexpr float32_t BOSS_INTERVAL = 150.0f; // a boss group on every two and a half minutes of the clock
// the final boss *is* the group due at WIN_SECONDS, so the run's length has to be a whole number of
// boss intervals or the last group arrives after the clock the win is measured at
static_assert(WIN_SECONDS == BOSS_INTERVAL * (float32_t)(int32_t)(WIN_SECONDS / BOSS_INTERVAL), "WIN_SECONDS must be a whole number of BOSS_INTERVALs");
constexpr float32_t BOSS_HEALTH = 900.0f; // a boss of the first group; every later group is BOSS_GROWTH more
constexpr float32_t BOSS_GROWTH = 0.6f;
constexpr float32_t BOSS_FINAL_HEALTH = 3.0f;  // the final boss, over its group's health
constexpr float32_t DIFFICULTY_HEALTH = 0.18f; // an enemy's health, damage and speed climb per minute by these
constexpr float32_t DIFFICULTY_DAMAGE = 0.1f;
constexpr float32_t DIFFICULTY_SPEED = 0.03f;
constexpr uint32_t BOSS_GEMS = 6; // a boss drops a ring of gems, each worth BOSS_GEM_VALUE
constexpr uint32_t BOSS_GEM_VALUE = 12;
constexpr float32_t PICKUP_CHANCE = 0.025f; // a kill's chance of dropping a pickup; a boss always drops two
constexpr float32_t PICKUP_LIFE = 40.0f;    // seconds before a pickup fades
constexpr float32_t AXE_RADIUS = 150.0f;    // the axe clears the swarm this close to it - and a boss
constexpr float32_t AXE_DAMAGE = 140.0f;    // takes nothing from it, being the one thing a run is asked to fight
constexpr float32_t RAPID_SECONDS = 10.0f;  // the rifle: this long at RAPID_SCALE times the fire rate
constexpr float32_t RAPID_SCALE = 3.0f;
// The thrown daggers: the second weapon a level-up offers, and the first with modifiers of its own.
// A dagger flies in a line and cuts everything along it - what it goes *through* is the pierce, which
// is what makes it the answer to a column of enemies where the pistol is the answer to one.
constexpr float32_t DAGGER_RATE = 1.2f;       // throws a second
constexpr float32_t DAGGER_DAMAGE = 16.0f;    // times the damage scale, to each enemy it passes through
constexpr float32_t DAGGER_SPEED = 300.0f;    // world units a second
constexpr float32_t DAGGER_RANGE = 320.0f;    // how far one flies before it is spent
constexpr float32_t DAGGER_VOLLEY_GAP = 9.0f; // world units between the daggers of a line, across the throw
constexpr float32_t DAGGER_FAN_STEP = 0.20f;  // radians between the daggers of a fan
constexpr uint32_t RECORD_CAPACITY = 32768;   // sprites a frame may draw
constexpr uint32_t UPGRADE_CHOICES = 3;
// The level-up sheet: wide enough for the longest name beside the longest value, with the row's
// mark and the sheet's padding on top of them. A game dialog's width is stated rather than fitted
// (its height is the `fit`), so this is the number that decides whether a row reads or is cut.
constexpr float32_t LEVELUP_WIDTH = 460.0f;

enum rank_t : uint32_t
{
    RANK_ENEMY = 0,
    RANK_BOSS,
    RANK_FINAL,
};

enum layer_t : uint32_t
{
    LAYER_GROUND = 0,
    LAYER_DECORATION, // a plant or a stone over its sand tile: the pack draws them on transparency
    LAYER_GEM,
    LAYER_ENEMY,
    LAYER_PLAYER,
    LAYER_WEAPON,
    LAYER_COUNT,
};

enum sheet_id_t : uint32_t
{
    SHEET_TILES = 0,
    SHEET_ENEMIES,
    SHEET_PLAYERS,
    SHEET_WEAPONS,
    SHEET_COUNT,
};

// The upgrades are a small tree rather than a list: a **weapon** is offered from the start, and the
// **modifiers** of that weapon only once it is owned, which is what makes a build a build rather
// than a shuffle. `needs` is that edge; `excludes` is the other kind - two ways of throwing the same
// daggers, where taking one takes the other off the table.
enum upgrade_t : uint32_t
{
    UPGRADE_FIRE_RATE = 0,
    UPGRADE_DAMAGE,
    UPGRADE_SPEED,
    UPGRADE_PICKUP,
    UPGRADE_HEALTH,
    UPGRADE_BLADE, // the orbit, and its two modifiers
    UPGRADE_BLADE_DAMAGE,
    UPGRADE_BLADE_SPEED,
    UPGRADE_DAGGER, // the thrower, and its five
    UPGRADE_DAGGER_DAMAGE,
    UPGRADE_DAGGER_RATE,
    UPGRADE_DAGGER_PIERCE,
    UPGRADE_DAGGER_FAN,
    UPGRADE_DAGGER_RING,
    UPGRADE_COUNT,
    UPGRADE_NONE = UPGRADE_COUNT, // "this one stands on its own"
};

struct upgrade_info_t
{
    const char *name;
    const char *detail;
    uint32_t limit;    // UPGRADE_UNLIMITED, or how often it may be taken
    uint32_t needs;    // offered only once this one has been taken at least once
    uint32_t excludes; // no longer offered once this one has been taken
};
// `limit`: taken this often, an upgrade is no longer offered - and everything that *multiplies* the
// damage a second is never exhausted, because the enemies are never done scaling either. Capped at
// six each, fire rate and damage put a ceiling on the whole run (x1.2^6 by x1.25^6 is x11.4, and
// nothing a player did could pass it) while the minute kept adding health and bodies: the last
// third of a run was unwinnable by arithmetic rather than by play. Uncapped, a level always buys
// power and the build is what decides how much. What saturates is what a person stops feeling - a
// fifth +10% of foot speed or reach - or what there is no room for: eight knives on the orbit, and
// eight daggers in a throw.
constexpr uint32_t UPGRADE_UNLIMITED = UINT32_MAX;
// `detail` is the family's trailing label - "a count, a value, a shortcut" - so it is a **value and
// never a sentence**: the row is [mark] [name] [spacer] [detail] and both halves truncate at the
// end when the sheet is too narrow for them, which is what a description written in there looks
// like. What a thing *does* belongs in its name; the width below is what the longest pair needs.
static const upgrade_info_t UPGRADES[UPGRADE_COUNT] = {
    {"Faster pistol", "+20% fire rate", UPGRADE_UNLIMITED, UPGRADE_NONE, UPGRADE_NONE},
    {"Heavier rounds", "+25% damage", UPGRADE_UNLIMITED, UPGRADE_NONE, UPGRADE_NONE},
    {"Quicker feet", "+10% speed", 4, UPGRADE_NONE, UPGRADE_NONE},
    {"Wider reach", "+35% pickup", 4, UPGRADE_NONE, UPGRADE_NONE},
    {"Tougher hide", "+20 health", 8, UPGRADE_NONE, UPGRADE_NONE},
    {"Another blade", "+1 knife", 8, UPGRADE_NONE, UPGRADE_NONE},
    {"Sharper blades", "+30% damage", UPGRADE_UNLIMITED, UPGRADE_BLADE, UPGRADE_NONE},
    {"Faster orbit", "+25% spin", 5, UPGRADE_BLADE, UPGRADE_NONE},
    {"Throwing dagger", "+1 dagger", 8, UPGRADE_NONE, UPGRADE_NONE},
    {"Honed daggers", "+30% damage", UPGRADE_UNLIMITED, UPGRADE_DAGGER, UPGRADE_NONE},
    {"Quicker hands", "+25% throw rate", UPGRADE_UNLIMITED, UPGRADE_DAGGER, UPGRADE_NONE},
    {"Piercing daggers", "+1 pierce", 6, UPGRADE_DAGGER, UPGRADE_NONE},
    {"Fanned throw", "aimed spread", 1, UPGRADE_DAGGER, UPGRADE_DAGGER_RING},
    {"Circling throw", "all around you", 1, UPGRADE_DAGGER, UPGRADE_DAGGER_FAN},
};

// the pickups: what a kill sometimes leaves and a boss always does, collected on contact
enum pickup_kind_t : uint32_t
{
    PICKUP_AXE = 0, // a burst that hits everything within AXE_RADIUS
    PICKUP_RIFLE,   // RAPID_SECONDS of rapid fire
    PICKUP_MAGNET,  // every gem on the field flies to the player
    PICKUP_CRATE,   // an upgrade, chosen as at a level-up; a boss's drop
    PICKUP_COUNT,
};
static const char *const PICKUP_SPRITES[PICKUP_COUNT] = {"axe", "rifle", "magnet", "crate"};

static const char *const SHEET_FILES[SHEET_COUNT] = {"tiles.pdoc", "enemies.pdoc", "players.pdoc", "weapons.pdoc"};

// ---- the art ------------------------------------------------------------------------------
// Four sheet documents over the desert pack's packed grids, named by hand after
// `pyco-sheetc --import grid` numbered them. A cell is a sheet and a rectangle in texture
// space; the renderer needs nothing else about it.

struct cell_t
{
    uint32_t sheet;
    vector4_t uv; // x, y, width, height in texture space
    vector2_t size;
};

struct assets_t
{
    ui::sheet_t sheets[SHEET_COUNT];
    image_t images[SHEET_COUNT];
    graphics::texture_t textures[SHEET_COUNT];
    bool ready;
};

static bool _load_assets(assets_t *assets, allocator_t *allocator)
{
    assets->ready = true;
    for (uint32_t sheet_index = 0; sheet_index < SHEET_COUNT; sheet_index++)
    {
        char path[filesystem::MAXIMUM_PATH];
        snprintf(path, sizeof(path), "%s/assets/%s", SURVIVORS_DIRECTORY, SHEET_FILES[sheet_index]);
        if (!ui::sheet_load(path, &assets->sheets[sheet_index], allocator) || !assets->sheets[sheet_index].image_path || !image_load(&assets->images[sheet_index], allocator, assets->sheets[sheet_index].image_path))
        {
            log_error("survivors: %s", error());
            assets->ready = false;
        }
    }
    return assets->ready;
}

static void _free_assets(assets_t *assets)
{
    for (uint32_t sheet_index = 0; sheet_index < SHEET_COUNT; sheet_index++)
    {
        image_free(&assets->images[sheet_index]);
        ui::sheet_free(&assets->sheets[sheet_index]);
    }
}

static cell_t _cell(const assets_t *assets, uint32_t sheet, const char *name)
{
    cell_t cell = {sheet, {0, 0, 1, 1}, {TILE, TILE}};
    const ui::sprite_t *sprite = ui::sheet_find(assets->sheets[sheet], name);
    if (!sprite)
    {
        log_warn("survivors: no sprite '%s' in %s", name, SHEET_FILES[sheet]);
        return cell;
    }
    float32_t width = (float32_t)maximum(assets->sheets[sheet].width, 1u);
    float32_t height = (float32_t)maximum(assets->sheets[sheet].height, 1u);
    cell.uv = {sprite->region.x / width, sprite->region.y / height, sprite->region.width / width, sprite->region.height / height};
    cell.size = {sprite->region.width, sprite->region.height};
    return cell;
}

// ---- the model: the tree, its types and its aspects ------------------------------------------

struct enemy_t
{
    uint32_t kind;
    float32_t health;
    float32_t maximum_health;
    float32_t damage;
    float32_t speed;
    float32_t hit_flash; // seconds of white left
    float32_t phase;     // the walk cycle
    float32_t scale;     // the sprite over its cell: 1 for a kind, 2 for a boss, 3 for the final one
    uint32_t xp;
    uint32_t rank; // rank_t
};

struct player_t
{
    float32_t health;
    float32_t maximum_health;
    float32_t speed;
    float32_t pickup_radius;
    float32_t invulnerable; // seconds left after a hit
    float32_t damage_scale;
    float32_t fire_rate_scale;
    float32_t rapid; // seconds of rapid fire left
    float32_t phase;
    uint32_t xp;
    uint32_t xp_next;
    uint32_t level;
    uint32_t kills;
    uint32_t upgrades[UPGRADE_COUNT]; // how often each was taken, against UPGRADES[].limit
    bool facing_left;
    bool dead;
};

struct pickup_t
{
    uint32_t kind; // pickup_kind_t
    float32_t life;
};

struct bullet_t
{
    float32_t damage;
    float32_t life;
    uint32_t pierce;       // enemies it may still go through after the one it hits: 0 is the pistol's
    nodes::node_t skipped; // the last one it cut, so a dagger overlapping it for three frames cuts once
};

struct gem_t
{
    uint32_t value;
    bool magnet;
};

struct pistol_t
{
    float32_t rate; // shots a second
    float32_t damage;
    float32_t cooldown;
    float32_t bullet_speed;
    float32_t range;
};

struct orbit_t
{
    float32_t radius;
    float32_t angular_speed;
    float32_t angle;
    float32_t damage; // a second, to what a blade overlaps
};

struct blade_t
{
    float32_t offset; // radians around the orbit
};

// How a throw leaves the player: all of them the way you are aiming, a fan about that way, or
// evenly all around. It is a property of the weapon and not of the throw, because it is a choice
// a level-up made once.
enum throw_pattern_t : uint32_t
{
    THROW_LINE = 0,
    THROW_FAN,
    THROW_RING,
};

struct thrower_t
{
    float32_t rate; // throws a second
    float32_t cooldown;
    float32_t damage;
    float32_t speed;
    float32_t range;
    uint32_t count;   // daggers a throw
    uint32_t pierce;  // enemies one dagger goes through beyond the first
    uint32_t pattern; // throw_pattern_t
};

struct chunk_t
{
    int32_t x, y;
};

// The spawner is one node under the arena: its column is the cursor over the clock - the trickle's
// timer, the waves and the boss groups that have already come - so a fresh arena is a fresh cursor
// and nothing about the pacing lives in a static.
struct spawner_t
{
    float32_t timer; // the trickle
    uint32_t spawned;
    uint32_t wave;        // waves so far; the next is due at (wave + 1) * WAVE_INTERVAL
    uint32_t boss_groups; // boss groups so far; the next is due at (boss_groups + 1) * BOSS_INTERVAL
    bool final_spawned;   // the last group was the final boss: no group comes after it
};

struct body_t
{
    vector2_t position;
    vector2_t velocity;
    float32_t radius;
};

struct sprite_t
{
    vector4_t uv;
    vector2_t size;
    vector2_t position;
    color_t tint;
    float32_t rotation;
    uint32_t sheet;
    uint32_t layer;
    bool flip;
};

struct types_t
{
    nodes::type_t arena, chunk, ground, player, enemy, bullet, gem, pickup, pistol, orbit, blade, thrower, spawner;
    nodes::aspect_t body, sprite;
    nodes::column_t body_column, sprite_column;
    nodes::column_t bullet_column, gem_column, pickup_column; // what a spawn's record names
};

// One registration for every tree: the live one, the template one, and every scratch tree a
// worker builds a chunk in. Cross-tree clone matches by name, so this is what "the same types"
// means and the one place it is said.
constexpr uint32_t KIND_COUNT = 4; // the enemy kinds, in KINDS below

// the enemy kinds' names in their table's order, which is below: what the inspector shows for an enemy's `kind`
static void _kind_names(const char **names);

static void _register_types(nodes::tree_t *tree, types_t *types)
{
    using namespace nodes;
    // The three columns a person watches in the node panel (I) say their parts: a structure of members,
    // each by its kind, so the panel shows fields rather than a header over bytes
    aspect_builder_t body_builder = begin_aspect(tree, "body");
    types->body_column = add_column(&body_builder, "body", sizeof(body_t), alignof(body_t), value_kind_t::structure);
    add_member(&body_builder, types->body_column, "position", offsetof(body_t, position), sizeof(vector2_t), value_kind_t::vector2);
    add_member(&body_builder, types->body_column, "velocity", offsetof(body_t, velocity), sizeof(vector2_t), value_kind_t::vector2);
    add_member(&body_builder, types->body_column, "radius", offsetof(body_t, radius), sizeof(float32_t), value_kind_t::float32);
    set_column_description(&body_builder, types->body_column, {.description = "where a thing on the field is and where it is going, in world units"});
    types->body = end_aspect(&body_builder);
    aspect_builder_t sprite_builder = begin_aspect(tree, "sprite");
    color_t white = {1, 1, 1, 1};
    sprite_t sprite_default = {};
    sprite_default.tint = white;
    types->sprite_column = add_column(&sprite_builder, "sprite", sizeof(sprite_t), alignof(sprite_t), value_kind_t::raw, &sprite_default);
    types->sprite = end_aspect(&sprite_builder);

    types->arena = register_type(tree, "arena", sizeof(uint32_t), alignof(uint32_t));

    type_builder_t chunk_builder = begin_type(tree, "chunk");
    add_column(&chunk_builder, "chunk", sizeof(chunk_t), alignof(chunk_t));
    add_transform2(&chunk_builder);
    types->chunk = end_type(&chunk_builder);

    type_builder_t ground_builder = begin_type(tree, "ground");
    add_column(&ground_builder, "variant", sizeof(uint32_t), alignof(uint32_t));
    add_transform2(&ground_builder);
    add_aspect(&ground_builder, types->sprite);
    types->ground = end_type(&ground_builder);

    type_builder_t player_builder = begin_type(tree, "player");
    column_t player_column = add_column(&player_builder, "player", sizeof(player_t), alignof(player_t), value_kind_t::structure);
    static const struct
    {
        const char *name;
        uint32_t offset;
        value_kind_t kind;
    } PLAYER_MEMBERS[] = {
        {"health", offsetof(player_t, health), value_kind_t::float32},
        {"maximum_health", offsetof(player_t, maximum_health), value_kind_t::float32},
        {"speed", offsetof(player_t, speed), value_kind_t::float32},
        {"pickup_radius", offsetof(player_t, pickup_radius), value_kind_t::float32},
        {"invulnerable", offsetof(player_t, invulnerable), value_kind_t::float32},
        {"damage_scale", offsetof(player_t, damage_scale), value_kind_t::float32},
        {"fire_rate_scale", offsetof(player_t, fire_rate_scale), value_kind_t::float32},
        {"rapid", offsetof(player_t, rapid), value_kind_t::float32},
        {"xp", offsetof(player_t, xp), value_kind_t::uint32},
        {"xp_next", offsetof(player_t, xp_next), value_kind_t::uint32},
        {"level", offsetof(player_t, level), value_kind_t::uint32},
        {"kills", offsetof(player_t, kills), value_kind_t::uint32},
        {"facing_left", offsetof(player_t, facing_left), value_kind_t::boolean},
        {"dead", offsetof(player_t, dead), value_kind_t::boolean},
    };
    for (uint32_t member = 0; member < PYCO_COUNT_OF(PLAYER_MEMBERS); member++)
    {
        add_member(&player_builder, player_column, PLAYER_MEMBERS[member].name, PLAYER_MEMBERS[member].offset, value_kind_size(PLAYER_MEMBERS[member].kind), PLAYER_MEMBERS[member].kind);
    }
    set_column_description(&player_builder, player_column, {.description = "the survivor: health, the run's tallies and what the upgrades scaled"});
    add_aspect(&player_builder, types->body);
    add_aspect(&player_builder, types->sprite);
    types->player = end_type(&player_builder);

    type_builder_t enemy_builder = begin_type(tree, "enemy");
    column_t enemy_column = add_column(&enemy_builder, "enemy", sizeof(enemy_t), alignof(enemy_t), value_kind_t::structure);
    static const struct
    {
        const char *name;
        uint32_t offset;
        value_kind_t kind;
        column_description_t said;
    } ENEMY_MEMBERS[] = {
        {"kind", offsetof(enemy_t, kind), value_kind_t::uint32, {}},
        {"health", offsetof(enemy_t, health), value_kind_t::float32, {}},
        {"maximum_health", offsetof(enemy_t, maximum_health), value_kind_t::float32, {}},
        {"damage", offsetof(enemy_t, damage), value_kind_t::float32, {}},
        {"speed", offsetof(enemy_t, speed), value_kind_t::float32, {}},
        {"hit_flash", offsetof(enemy_t, hit_flash), value_kind_t::float32, {.description = "seconds of white left"}},
        {"scale", offsetof(enemy_t, scale), value_kind_t::float32, {.description = "the sprite over its cell: 1 for a kind, 2 for a boss, 3 for the final one"}},
        {"xp", offsetof(enemy_t, xp), value_kind_t::uint32, {}},
        {"rank", offsetof(enemy_t, rank), value_kind_t::uint32, {}},
    };
    // a kind and a rank by their names: the tree copies them at end_type
    const char *kind_names[KIND_COUNT];
    _kind_names(kind_names);
    static const char *const RANK_NAMES[] = {"enemy", "boss", "final"};
    for (uint32_t member = 0; member < PYCO_COUNT_OF(ENEMY_MEMBERS); member++)
    {
        column_description_t said = ENEMY_MEMBERS[member].said;
        if (ENEMY_MEMBERS[member].offset == offsetof(enemy_t, kind))
        {
            said = {.description = "its row in the kinds' table", .value_names = kind_names, .value_count = KIND_COUNT};
        }
        else if (ENEMY_MEMBERS[member].offset == offsetof(enemy_t, rank))
        {
            said = {.description = "rank_t", .value_names = RANK_NAMES, .value_count = PYCO_COUNT_OF(RANK_NAMES)};
        }
        add_member(&enemy_builder, enemy_column, ENEMY_MEMBERS[member].name, ENEMY_MEMBERS[member].offset, value_kind_size(ENEMY_MEMBERS[member].kind), ENEMY_MEMBERS[member].kind, said);
    }
    set_column_description(&enemy_builder, enemy_column, {.description = "one of the horde: its kind and rank, its health, and how it hits"});
    add_aspect(&enemy_builder, types->body);
    add_aspect(&enemy_builder, types->sprite);
    types->enemy = end_type(&enemy_builder);

    type_builder_t bullet_builder = begin_type(tree, "bullet");
    types->bullet_column = add_column(&bullet_builder, "bullet", sizeof(bullet_t), alignof(bullet_t));
    add_aspect(&bullet_builder, types->body);
    add_aspect(&bullet_builder, types->sprite);
    types->bullet = end_type(&bullet_builder);

    type_builder_t gem_builder = begin_type(tree, "gem");
    types->gem_column = add_column(&gem_builder, "gem", sizeof(gem_t), alignof(gem_t));
    add_aspect(&gem_builder, types->body);
    add_aspect(&gem_builder, types->sprite);
    types->gem = end_type(&gem_builder);

    type_builder_t pickup_builder = begin_type(tree, "pickup");
    types->pickup_column = add_column(&pickup_builder, "pickup", sizeof(pickup_t), alignof(pickup_t));
    add_aspect(&pickup_builder, types->body);
    add_aspect(&pickup_builder, types->sprite);
    types->pickup = end_type(&pickup_builder);

    type_builder_t pistol_builder = begin_type(tree, "pistol");
    add_column(&pistol_builder, "pistol", sizeof(pistol_t), alignof(pistol_t));
    types->pistol = end_type(&pistol_builder);

    type_builder_t thrower_builder = begin_type(tree, "thrower");
    add_column(&thrower_builder, "thrower", sizeof(thrower_t), alignof(thrower_t));
    types->thrower = end_type(&thrower_builder);

    type_builder_t orbit_builder = begin_type(tree, "orbit");
    add_column(&orbit_builder, "orbit", sizeof(orbit_t), alignof(orbit_t));
    add_transform2(&orbit_builder);
    types->orbit = end_type(&orbit_builder);

    type_builder_t blade_builder = begin_type(tree, "blade");
    add_column(&blade_builder, "blade", sizeof(blade_t), alignof(blade_t));
    add_transform2(&blade_builder);
    add_aspect(&blade_builder, types->sprite);
    types->blade = end_type(&blade_builder);

    type_builder_t spawner_builder = begin_type(tree, "spawner");
    add_column(&spawner_builder, "spawner", sizeof(spawner_t), alignof(spawner_t));
    types->spawner = end_type(&spawner_builder);
}

// ---- the enemy kinds ------------------------------------------------------------------------

struct kind_t
{
    const char *name;
    const char *frames[3];
    float32_t health, speed, damage;
    uint32_t xp;
    float32_t from_minute; // when the spawner starts offering it
    float32_t weight;
};

static const kind_t KINDS[KIND_COUNT] = {
    {"scorpion", {"scorpion_a", "scorpion_b", "scorpion_c"}, 8.0f, 72.0f, 6.0f, 1, 0.0f, 1.0f},
    {"beetle", {"beetle_a", "beetle_b", "beetle_c"}, 22.0f, 52.0f, 10.0f, 2, 1.0f, 0.8f},
    {"flame", {"flame_a", "flame_b", "flame_c"}, 40.0f, 62.0f, 14.0f, 4, 2.5f, 0.6f},
    {"brute", {"brute_a", "brute_b", "brute_c"}, 130.0f, 36.0f, 25.0f, 10, 4.5f, 0.35f},
};

static void _kind_names(const char **names)
{
    for (uint32_t kind_index = 0; kind_index < KIND_COUNT; kind_index++)
    {
        names[kind_index] = KINDS[kind_index].name;
    }
}

// a boss is the brute's frames at twice the size: slow, heavy, and a lot of health that climbs
// with every group that has come before it; the final boss is the same at three times the size
constexpr uint32_t BOSS_KIND = 3;
static const char *const BOSS_NAME = "Brute king";
static const char *const BOSS_FINAL_NAME = "Brute emperor";

// how many bosses a group brings: one, then two, then the final boss alone at WIN_SECONDS
static uint32_t _boss_count(uint32_t group)
{
    return 1 + group / 2;
}

static bool _boss_group_is_final(uint32_t group)
{
    return (float32_t)(group + 1) * BOSS_INTERVAL >= WIN_SECONDS;
}

// What a system asks to be created while it walks the body view. A create inside the walk grows
// the aspect and moves the columns under the walk - the pistol's bullet and a kill's gem both did
// it - so a spawn is recorded into the game's commands buffer and the buffer applied once every
// walk of the frame is over: the mirror of destroy_later. One buffer, because one thread records:
// the weapons and the hits run on the main thread; a job that spawned would fill its own, applied
// in job order.
enum spawn_kind_t : uint32_t
{
    SPAWN_GEM = 0,
    SPAWN_PICKUP,
    SPAWN_BULLET,
};

// what a bullet is drawn as and how big it is: the pistol's round, or a thrown dagger
enum bullet_kind_t : uint32_t
{
    BULLET_ROUND = 0,
    BULLET_DAGGER,
};

struct spawn_t
{
    uint32_t kind; // spawn_kind_t
    vector2_t position;
    vector2_t velocity;
    float32_t damage;
    float32_t life;
    uint32_t value;  // the gem's value, the pickup's kind, or the bullet's (bullet_kind_t)
    uint32_t pierce; // a bullet's: how many enemies it goes through after the first
};

// ---- the game ----------------------------------------------------------------------------------

struct chunk_record_t
{
    int32_t x, y;
    nodes::node_t node;
};

struct chunk_job_t
{
    nodes::tree_t tree; // the worker's own, freed once the chunk is cloned in
    types_t types;
    int32_t x, y;
    uint64_t seed;
    cell_t ground_cells[8];
    uint32_t ground_cell_count;
    cell_t decoration_cells[8];
    uint32_t decoration_cell_count;
    allocator_t *allocator;
    bool built;
};

struct game_t
{
    allocator_t *allocator;
    nodes::tree_t tree;
    nodes::tree_t templates;
    types_t types;
    types_t template_types;
    nodes::node_t arena;
    nodes::node_t player;
    nodes::node_t spawner;
    nodes::node_t enemy_templates[KIND_COUNT];
    nodes::node_t boss_template;
    nodes::node_t final_template;
    nodes::node_t pistol_template;
    nodes::node_t orbit_template; // the orbit with one blade under it
    nodes::node_t blade_template;
    nodes::node_t thrower_template;
    cell_t kind_cells[KIND_COUNT][3];
    cell_t player_cells[4];
    cell_t bullet_cell, knife_cell, gem_cell;
    cell_t pickup_cells[PICKUP_COUNT];
    cell_t ground_cells[8];
    uint32_t ground_cell_count;
    cell_t decoration_cells[8];
    uint32_t decoration_cell_count;
    random_t random;
    uint64_t seed;
    float32_t clock; // seconds of play
    vector2_t aim;   // a world direction the pointer gave this frame, or nothing: what a thrown dagger follows
    bool choosing;   // an upgrade is being chosen: a dialog holds the simulation while it is up
    bool paused;     // the person pressed pause: the pause dialog is up and the clock stands still
    bool over;       // dead, or ten minutes
    bool won;
    bool levelup_focused; // the dialog's first row was handed the cursor on the frame it opened
    bool gameover_focused;
    bool pause_focused;
    uint32_t offered[UPGRADE_CHOICES];
    uint32_t offered_count; // the rows the dialog shows: fewer than UPGRADE_CHOICES once upgrades run out
    uint32_t enemies_alive;
    nodes::commands_t spawns; // this frame's deferred creates
    // the streamed chunks
    list_t<chunk_record_t> chunks;
    list_t<chunk_job_t *> chunk_jobs;
    jobs::context_t jobs;
    // sounds
    audio::context_t mixer;
    audio::sound_t sound_shoot, sound_hurt, sound_coin, sound_explosion, sound_lose, sound_select;
    // this frame's grid over the body rows
    uint32_t *grid_counts; // GRID_CELLS * GRID_CELLS + 1, the prefix sums
    uint32_t *grid_rows;   // body rows, grouped by cell
    vector2_t grid_origin;
    // the systems' clocks, for --benchmark
    float64_t cost_grid, cost_chase, cost_separation, cost_integrate, cost_weapons, cost_hits, cost_pose, cost_records;
};

static float32_t _length(vector2_t vector)
{
    return sqrtf(vector.x * vector.x + vector.y * vector.y);
}

// the argument matcher for --upgrade: is `part` in `name`, whatever the case
static bool _name_contains(const char *name, const char *part)
{
    for (uint32_t start = 0; name[start]; start++)
    {
        uint32_t index = 0;
        while (part[index] && name[start + index] && tolower((unsigned char)name[start + index]) == tolower((unsigned char)part[index]))
        {
            index++;
        }
        if (!part[index])
        {
            return true;
        }
    }
    return part[0] == 0;
}

static vector2_t _normalized(vector2_t vector)
{
    float32_t length = _length(vector);
    return length > 0.0001f ? vector / length : vector2_t{0, 0};
}

static void _play(game_t *game, audio::sound_t sound)
{
    if (audio::is_valid(game->mixer) && audio::is_valid(game->mixer, sound))
    {
        audio::play(game->mixer, sound);
    }
}

// ---- the aspect rows of one node, which is how a system reaches what another one wrote -----------

static body_t *_body(game_t *game, nodes::node_t node)
{
    return (body_t *)nodes::aspect_field(&game->tree, node, game->types.body, game->types.body_column);
}

static sprite_t *_sprite(game_t *game, nodes::node_t node)
{
    return (sprite_t *)nodes::aspect_field(&game->tree, node, game->types.sprite, game->types.sprite_column);
}

// where a posed node was put by the last update
static vector2_t _world_position(game_t *game, nodes::node_t node)
{
    const shapes::transform_t *world = nodes::world_matrix2(&game->tree, node);
    return world ? vector2_t{world->e, world->f} : vector2_t{0, 0};
}

static player_t *_player(game_t *game)
{
    return (player_t *)nodes::data(&game->tree, game->player);
}

// The frame's body rows and the joins to their nodes' own: what a row is, is its
// node's type, and an enemy's own row is its owner row in the enemy pool - no word in the body
// says it, and no handle is asked for a row. Valid as the view is: until the frame's spawns.
struct bodies_t
{
    body_t *rows;
    const nodes::node_t *handles;
    const nodes::type_t *owner_types;
    const uint32_t *owner_rows;
    uint32_t count;
    enemy_t *enemies; // the enemy pool's rows, which owner_rows index for an enemy's body
};

static bodies_t _bodies(game_t *game, const nodes::aspect_view_t &view)
{
    bodies_t bodies = {(body_t *)view.columns[game->types.body_column.index - 1], view.handles, view.owner_types, view.owner_rows, view.count, nullptr};
    bodies.enemies = (enemy_t *)nodes::view(&game->tree, game->types.enemy).data;
    return bodies;
}

static bool _is(const nodes::type_t *owner_types, uint32_t row, nodes::type_t type)
{
    return owner_types[row].index == type.index;
}

static enemy_t *_enemy_at(const bodies_t &bodies, uint32_t row)
{
    return &bodies.enemies[bodies.owner_rows[row]];
}

static void _set_cell(sprite_t *sprite, const cell_t &cell, uint32_t layer)
{
    sprite->uv = cell.uv;
    sprite->size = cell.size;
    sprite->sheet = cell.sheet;
    sprite->layer = layer;
}

// ---- the templates: the kinds and the weapons, in a tree of their own ------------------------------

static nodes::node_t _enemy_template(game_t *game, const char *name, uint32_t kind_index, float32_t health, float32_t speed, float32_t damage, uint32_t xp, float32_t radius, float32_t scale, uint32_t rank)
{
    using namespace nodes;
    tree_t *templates = &game->templates;
    types_t *types = &game->template_types;
    node_t node = create(templates, types->enemy);
    set_name(templates, node, name);
    enemy_t *enemy = (enemy_t *)data(templates, node);
    enemy->kind = kind_index;
    enemy->health = health;
    enemy->maximum_health = health;
    enemy->damage = damage;
    enemy->speed = speed;
    enemy->scale = scale;
    enemy->xp = xp;
    enemy->rank = rank;
    body_t *body = (body_t *)aspect_field(templates, node, types->body, types->body_column);
    body->radius = radius;
    sprite_t *sprite = (sprite_t *)aspect_field(templates, node, types->sprite, types->sprite_column);
    _set_cell(sprite, game->kind_cells[kind_index][0], LAYER_ENEMY);
    sprite->size = sprite->size * scale;
    return node;
}

static void _build_templates(game_t *game)
{
    using namespace nodes;
    tree_t *templates = &game->templates;
    types_t *types = &game->template_types;
    for (uint32_t kind_index = 0; kind_index < KIND_COUNT; kind_index++)
    {
        const kind_t &kind = KINDS[kind_index];
        game->enemy_templates[kind_index] = _enemy_template(game, kind.name, kind_index, kind.health, kind.speed, kind.damage, kind.xp, kind_index == BOSS_KIND ? 11.0f : 8.0f, 1.0f, RANK_ENEMY);
    }
    game->boss_template = _enemy_template(game, "boss", BOSS_KIND, BOSS_HEALTH, 46.0f, 40.0f, 0, 22.0f, 2.0f, RANK_BOSS);
    game->final_template = _enemy_template(game, "final", BOSS_KIND, BOSS_HEALTH, 52.0f, 60.0f, 0, 33.0f, 3.0f, RANK_FINAL);
    game->pistol_template = create(templates, types->pistol);
    set_name(templates, game->pistol_template, "pistol");
    *(pistol_t *)data(templates, game->pistol_template) = {2.0f, 8.0f, 0.0f, 320.0f, 260.0f};

    game->thrower_template = create(templates, types->thrower);
    set_name(templates, game->thrower_template, "thrower");
    *(thrower_t *)data(templates, game->thrower_template) = {DAGGER_RATE, 0.0f, DAGGER_DAMAGE, DAGGER_SPEED, DAGGER_RANGE, 1, 1, THROW_LINE};

    game->orbit_template = create(templates, types->orbit);
    set_name(templates, game->orbit_template, "orbit");
    *(orbit_t *)data(templates, game->orbit_template) = {34.0f, 3.2f, 0.0f, 28.0f};
    game->blade_template = create(templates, types->blade);
    set_name(templates, game->blade_template, "blade");
    attach(templates, game->blade_template, game->orbit_template);
    sprite_t *blade_sprite = (sprite_t *)aspect_field(templates, game->blade_template, types->sprite, types->sprite_column);
    _set_cell(blade_sprite, game->knife_cell, LAYER_WEAPON);
}

// ---- the live tree ------------------------------------------------------------------------------

// The difficulty is the clock: an enemy spawned at minute m carries its kind's numbers scaled by
// it, so the field the player has grown into keeps growing with them - a boss brings its own
// health and takes only the damage and the speed of the minute
static nodes::node_t _spawn_from(game_t *game, nodes::node_t enemy_template, vector2_t position)
{
    using namespace nodes;
    node_t enemy = clone(&game->templates, enemy_template, &game->tree, game->arena);
    body_t *body = _body(game, enemy);
    body->position = position;
    sprite_t *sprite = _sprite(game, enemy);
    sprite->position = position;
    enemy_t *stats = (enemy_t *)data(&game->tree, enemy);
    stats->phase = random_float(&game->random) * 6.0f;
    float32_t minutes = game->clock / 60.0f;
    if (stats->rank == RANK_ENEMY)
    {
        stats->maximum_health *= 1.0f + DIFFICULTY_HEALTH * minutes;
        stats->health = stats->maximum_health;
    }
    stats->damage *= 1.0f + DIFFICULTY_DAMAGE * minutes;
    stats->speed *= 1.0f + DIFFICULTY_SPEED * minutes;
    game->enemies_alive++;
    return enemy;
}

static void _spawn_enemy(game_t *game, uint32_t kind_index, vector2_t position)
{
    _spawn_from(game, game->enemy_templates[kind_index], position);
}

// a boss of a group: the health climbs with the groups before it, and the final one is a wall
static nodes::node_t _spawn_boss(game_t *game, uint32_t group, vector2_t position)
{
    bool final = _boss_group_is_final(group);
    nodes::node_t boss = _spawn_from(game, final ? game->final_template : game->boss_template, position);
    enemy_t *enemy = (enemy_t *)nodes::data(&game->tree, boss);
    enemy->maximum_health = BOSS_HEALTH * (1.0f + BOSS_GROWTH * (float32_t)group) * (final ? BOSS_FINAL_HEALTH : 1.0f);
    enemy->health = enemy->maximum_health;
    return boss;
}

// a kind dealt from the weights in force at that minute; `bias` tilts the deal toward the newer
// kinds, which is what a wave is made of
static uint32_t _roll_kind(game_t *game, float32_t minutes, float32_t bias)
{
    float32_t weights[KIND_COUNT];
    float32_t total = 0.0f;
    for (uint32_t kind_index = 0; kind_index < KIND_COUNT; kind_index++)
    {
        weights[kind_index] = minutes >= KINDS[kind_index].from_minute ? KINDS[kind_index].weight * (1.0f + bias * (float32_t)kind_index) : 0.0f;
        total += weights[kind_index];
    }
    float32_t roll = random_float(&game->random) * total;
    for (uint32_t kind_index = 0; kind_index < KIND_COUNT; kind_index++)
    {
        if (roll < weights[kind_index])
        {
            return kind_index;
        }
        roll -= weights[kind_index];
    }
    return 0;
}

// the boss on the field the HUD draws the bar for - the highest rank, then the most health - and
// how many there are; read through the view, so nothing's version moves
struct boss_view_t
{
    nodes::node_t node;
    uint32_t count;
    uint32_t rank;
};

static boss_view_t _boss_on_field(game_t *game)
{
    boss_view_t result = {};
    nodes::view_t enemies = nodes::view(&game->tree, game->types.enemy);
    float32_t best = -1.0f;
    for (uint32_t row = 0; row < enemies.count; row++)
    {
        const enemy_t *enemy = (const enemy_t *)((const uint8_t *)enemies.data + (size_t)row * enemies.stride);
        if (enemy->rank == RANK_ENEMY)
        {
            continue;
        }
        result.count++;
        if (enemy->rank > result.rank || (enemy->rank == result.rank && enemy->maximum_health > best))
        {
            result.node = enemies.handles[row];
            result.rank = enemy->rank;
            best = enemy->maximum_health;
        }
    }
    return result;
}

static vector2_t _on_ring(vector2_t centre, float32_t angle, float32_t radius)
{
    return centre + vector2_t{cosf(angle), sinf(angle)} * radius;
}

// the pinned-time puppet's input, the three things a person does in order: flee what is within
// reach, weighted by nearness; walk to the nearest gem when nothing is; drift when there is none
static vector2_t _puppet_input(game_t *game, float32_t simulated)
{
    const nodes::aspect_view_t bodies = nodes::aspect_view(&game->tree, game->types.body);
    const body_t *body = (const body_t *)bodies.columns[0];
    vector2_t centre = _body(game, game->player)->position;
    vector2_t away = {0, 0};
    vector2_t gem = {0, 0};
    float32_t nearest_gem = 240.0f;
    for (uint32_t row = 0; row < bodies.count; row++)
    {
        vector2_t from = centre - body[row].position;
        float32_t distance = _length(from);
        if (_is(bodies.owner_types, row, game->types.enemy) && distance < 90.0f && distance > 0.001f)
        {
            away = away + from * ((90.0f - distance) / (90.0f * distance));
        }
        else if ((_is(bodies.owner_types, row, game->types.gem) || _is(bodies.owner_types, row, game->types.pickup)) && distance < nearest_gem)
        {
            nearest_gem = distance;
            gem = from * -1.0f;
        }
    }
    if (_length(away) > 0.05f)
    {
        return _normalized(away);
    }
    if (nearest_gem < 240.0f)
    {
        return _normalized(gem);
    }
    float32_t turn = simulated * 1.4f;
    return {cosf(turn) + 0.35f, sinf(turn) * 0.7f};
}

static nodes::node_t _orbit_of(game_t *game)
{
    return nodes::child_named(&game->tree, game->player, "orbit");
}

static void _add_blade(game_t *game)
{
    using namespace nodes;
    node_t orbit = _orbit_of(game);
    if (!valid(&game->tree, orbit))
    {
        // the second weapon arrives whole: the orbit with its first blade, cloned from the template
        clone(&game->templates, game->orbit_template, &game->tree, game->player);
        return;
    }
    clone(&game->templates, game->blade_template, &game->tree, orbit); // one more, under the same orbit
    // the blades are spread evenly: their offsets are re-dealt from their order under the orbit
    uint32_t count = child_count(&game->tree, orbit);
    uint32_t index = 0;
    for (node_t blade = first_child(&game->tree, orbit); valid(&game->tree, blade); blade = next_sibling(&game->tree, blade))
    {
        ((blade_t *)data(&game->tree, blade))->offset = TAU * (float32_t)index / (float32_t)count;
        index++;
    }
}

static void _reset(game_t *game)
{
    using namespace nodes;
    tree_t *tree = &game->tree;
    if (valid(tree, game->arena))
    {
        destroy_subtree(tree, game->arena);
    }
    list_clear(&game->chunks);
    nodes::commands_clear(&game->spawns);
    random_seed(&game->random, game->seed);
    game->clock = 0.0f;
    game->aim = {};
    game->choosing = false;
    game->paused = false;
    game->over = false;
    game->won = false;
    game->enemies_alive = 0;

    game->arena = create(tree, game->types.arena);
    set_name(tree, game->arena, "arena");
    set_scope(tree, game->arena, true); // the loaded scene: what unique names are unique within

    game->player = create(tree, game->types.player);
    set_name(tree, game->player, "player");
    set_unique(tree, game->player, true);
    attach(tree, game->player, game->arena);
    player_t *player = _player(game);
    *player = {};
    player->health = 100.0f;
    player->maximum_health = 100.0f;
    player->speed = 110.0f;
    player->pickup_radius = 55.0f;
    player->damage_scale = 1.0f;
    player->fire_rate_scale = 1.0f;
    player->xp_next = 5;
    player->level = 1;
    body_t *body = _body(game, game->player);
    body->radius = 7.0f;
    sprite_t *sprite = _sprite(game, game->player);
    _set_cell(sprite, game->player_cells[0], LAYER_PLAYER);

    clone(&game->templates, game->pistol_template, tree, game->player); // the first weapon, a child of the player

    game->spawner = create(tree, game->types.spawner);
    set_name(tree, game->spawner, "spawner");
    attach(tree, game->spawner, game->arena);
}

// ---- the spatial grid: this frame's body rows by cell -----------------------------------------------

static uint32_t _grid_cell(const game_t *game, vector2_t position)
{
    int32_t x = (int32_t)floorf((position.x - game->grid_origin.x) / GRID_CELL);
    int32_t y = (int32_t)floorf((position.y - game->grid_origin.y) / GRID_CELL);
    x = clamp(x, 0, (int32_t)GRID_CELLS - 1);
    y = clamp(y, 0, (int32_t)GRID_CELLS - 1);
    return (uint32_t)y * GRID_CELLS + (uint32_t)x;
}

static void _build_grid(game_t *game, const nodes::aspect_view_t &bodies)
{
    const body_t *body = (const body_t *)bodies.columns[0];
    vector2_t centre = _body(game, game->player)->position;
    game->grid_origin = {centre.x - GRID_CELL * GRID_CELLS * 0.5f, centre.y - GRID_CELL * GRID_CELLS * 0.5f};
    uint32_t cell_count = GRID_CELLS * GRID_CELLS;
    game->grid_counts = allocate_array<uint32_t>(allocator_temporary(), cell_count + 1);
    game->grid_rows = allocate_array<uint32_t>(allocator_temporary(), bodies.count);
    for (uint32_t row = 0; row < bodies.count; row++)
    {
        game->grid_counts[_grid_cell(game, body[row].position) + 1]++;
    }
    for (uint32_t cell = 0; cell < cell_count; cell++)
    {
        game->grid_counts[cell + 1] += game->grid_counts[cell];
    }
    uint32_t *cursor = allocate_array<uint32_t>(allocator_temporary(), cell_count);
    for (uint32_t row = 0; row < bodies.count; row++)
    {
        uint32_t cell = _grid_cell(game, body[row].position);
        game->grid_rows[game->grid_counts[cell] + cursor[cell]] = row;
        cursor[cell]++;
    }
}

// every body row within `radius` of `position`, through the callback, which must not mutate the tree
typedef void (*grid_visit_t)(uint32_t row, void *user_data);

static void _grid_query(const game_t *game, const body_t *bodies, vector2_t position, float32_t radius, grid_visit_t visit, void *user_data)
{
    int32_t first_x = clamp((int32_t)floorf((position.x - radius - game->grid_origin.x) / GRID_CELL), 0, (int32_t)GRID_CELLS - 1);
    int32_t last_x = clamp((int32_t)floorf((position.x + radius - game->grid_origin.x) / GRID_CELL), 0, (int32_t)GRID_CELLS - 1);
    int32_t first_y = clamp((int32_t)floorf((position.y - radius - game->grid_origin.y) / GRID_CELL), 0, (int32_t)GRID_CELLS - 1);
    int32_t last_y = clamp((int32_t)floorf((position.y + radius - game->grid_origin.y) / GRID_CELL), 0, (int32_t)GRID_CELLS - 1);
    float32_t radius_squared = radius * radius;
    for (int32_t y = first_y; y <= last_y; y++)
    {
        for (int32_t x = first_x; x <= last_x; x++)
        {
            uint32_t cell = (uint32_t)y * GRID_CELLS + (uint32_t)x;
            for (uint32_t entry = game->grid_counts[cell]; entry < game->grid_counts[cell + 1]; entry++)
            {
                uint32_t row = game->grid_rows[entry];
                vector2_t difference = bodies[row].position - position;
                if (difference.x * difference.x + difference.y * difference.y <= radius_squared)
                {
                    visit(row, user_data);
                }
            }
        }
    }
}

// ---- the parallel systems: the chase and the separation, one row's velocity each ----------------

struct chase_t
{
    game_t *game;
    bodies_t bodies;
    vector2_t player_position;
    float32_t delta;
};

static void _chase_range(void *user_data, uint32_t begin, uint32_t end, uint32_t worker_index)
{
    PYCO_UNUSED(worker_index);
    chase_t *context = (chase_t *)user_data;
    for (uint32_t row = begin; row < end; row++)
    {
        body_t *body = &context->bodies.rows[row];
        if (!_is(context->bodies.owner_types, row, context->game->types.enemy))
        {
            continue;
        }
        // the enemy's own row through the join: read-only, as a worker's must be
        const enemy_t *enemy = _enemy_at(context->bodies, row);
        vector2_t toward = _normalized(context->player_position - body->position);
        body->velocity = toward * enemy->speed;
    }
}

// The one loop the frame's cost is: every enemy against every body in the cells around it. It walks
// the grid itself rather than through _grid_query, because a callback per neighbour was most of the
// frame at twenty thousand enemies - the benchmark is what said so.
static void _separate_range(void *user_data, uint32_t begin, uint32_t end, uint32_t worker_index)
{
    PYCO_UNUSED(worker_index);
    chase_t *context = (chase_t *)user_data;
    const game_t *game = context->game;
    body_t *bodies = context->bodies.rows;
    const nodes::type_t *owner_types = context->bodies.owner_types;
    for (uint32_t row = begin; row < end; row++)
    {
        body_t *body = &bodies[row];
        if (!_is(owner_types, row, game->types.enemy))
        {
            continue;
        }
        vector2_t position = body->position;
        float32_t radius = body->radius * 2.5f;
        int32_t first_x = clamp((int32_t)floorf((position.x - radius - game->grid_origin.x) / GRID_CELL), 0, (int32_t)GRID_CELLS - 1);
        int32_t last_x = clamp((int32_t)floorf((position.x + radius - game->grid_origin.x) / GRID_CELL), 0, (int32_t)GRID_CELLS - 1);
        int32_t first_y = clamp((int32_t)floorf((position.y - radius - game->grid_origin.y) / GRID_CELL), 0, (int32_t)GRID_CELLS - 1);
        int32_t last_y = clamp((int32_t)floorf((position.y + radius - game->grid_origin.y) / GRID_CELL), 0, (int32_t)GRID_CELLS - 1);
        vector2_t push = {0, 0};
        for (int32_t y = first_y; y <= last_y; y++)
        {
            for (int32_t x = first_x; x <= last_x; x++)
            {
                uint32_t cell = (uint32_t)y * GRID_CELLS + (uint32_t)x;
                for (uint32_t entry = game->grid_counts[cell]; entry < game->grid_counts[cell + 1]; entry++)
                {
                    uint32_t other = game->grid_rows[entry];
                    if (other == row || !_is(owner_types, other, game->types.enemy))
                    {
                        continue;
                    }
                    vector2_t difference = position - bodies[other].position;
                    float32_t distance_squared = difference.x * difference.x + difference.y * difference.y;
                    float32_t wanted = body->radius + bodies[other].radius;
                    if (distance_squared >= wanted * wanted)
                    {
                        continue;
                    }
                    if (distance_squared > 0.000001f)
                    {
                        float32_t distance = sqrtf(distance_squared);
                        push += difference * ((wanted - distance) / distance);
                    }
                    else
                    {
                        push += vector2_t{(float32_t)(row % 7) - 3.0f, (float32_t)(other % 5) - 2.0f}; // two on one point: any direction apart
                    }
                }
            }
        }
        body->velocity += push * 6.0f; // the jostle, added to the chase this row already wrote
    }
}

// ---- the serial systems -------------------------------------------------------------------------

struct hit_t
{
    game_t *game;
    bodies_t bodies;
    uint32_t self;
    float32_t damage;
    bool hit;
    bool ordinary_only;    // a boss is left alone: the axe's rule, and nothing else's
    nodes::node_t skipped; // one enemy this hit passes over: the one a dagger cut last frame
    nodes::node_t cut;     // what it did hit, so the caller can remember it
};

// what a weapon may hurt: an enemy, not one the caller is deliberately passing over, and - for the
// axe alone - not a boss
static bool _hittable(const hit_t *context, uint32_t row)
{
    if (!_is(context->bodies.owner_types, row, context->game->types.enemy))
    {
        return false;
    }
    if (nodes::equals(context->bodies.handles[row], context->skipped))
    {
        return false;
    }
    const enemy_t *enemy = _enemy_at(context->bodies, row);
    return !context->ordinary_only || enemy->rank == RANK_ENEMY;
}

static void _bullet_visit(uint32_t row, void *user_data)
{
    hit_t *context = (hit_t *)user_data;
    if (context->hit || !_hittable(context, row))
    {
        return;
    }
    enemy_t *enemy = _enemy_at(context->bodies, row);
    enemy->health -= context->damage;
    enemy->hit_flash = 0.12f;
    context->hit = true;
    context->cut = context->bodies.handles[row];
}

static void _blade_visit(uint32_t row, void *user_data)
{
    hit_t *context = (hit_t *)user_data;
    if (!_hittable(context, row))
    {
        return;
    }
    enemy_t *enemy = _enemy_at(context->bodies, row);
    enemy->health -= context->damage;
    enemy->hit_flash = 0.08f;
}

// a spawn recorded: the node, its data, its place under the arena, its body and its sprite - the sprite
// from the column's default (white) - made when the frame's buffer is applied
static void _spawn(game_t *game, const spawn_t &spawn)
{
    using namespace nodes;
    commands_t *commands = &game->spawns;
    const types_t &types = game->types;
    body_t body = {spawn.position, spawn.velocity, 0.0f};
    sprite_t sprite = {};
    sprite.tint = {1, 1, 1, 1};
    sprite.position = spawn.position;
    node_t node = {};
    if (spawn.kind == SPAWN_GEM)
    {
        node = create(commands, types.gem);
        gem_t gem = {spawn.value, false};
        set_field(commands, node, types.gem_column, &gem, sizeof(gem));
        body.radius = 4.0f;
        _set_cell(&sprite, game->gem_cell, LAYER_GEM);
        sprite.size = {10.0f, 10.0f};
    }
    else if (spawn.kind == SPAWN_PICKUP)
    {
        node = create(commands, types.pickup);
        pickup_t pickup = {spawn.value, spawn.life};
        set_field(commands, node, types.pickup_column, &pickup, sizeof(pickup));
        body.radius = 6.0f;
        _set_cell(&sprite, game->pickup_cells[spawn.value], LAYER_GEM);
        sprite.size = spawn.value == PICKUP_CRATE ? sprite.size : sprite.size * 0.75f; // the weapon cells are 24, the field's things 16
    }
    else
    {
        node = create(commands, types.bullet);
        bullet_t bullet = {spawn.damage, spawn.life, spawn.pierce, {}};
        set_field(commands, node, types.bullet_column, &bullet, sizeof(bullet));
        // a dagger is the knife the blades carry, thrown: the cell is upright, so it is turned
        // a quarter to lie along its flight
        bool dagger = spawn.value == BULLET_DAGGER;
        body.radius = dagger ? 5.0f : 3.0f;
        _set_cell(&sprite, dagger ? game->knife_cell : game->bullet_cell, LAYER_WEAPON);
        sprite.rotation = atan2f(spawn.velocity.y, spawn.velocity.x) + (dagger ? PI * 0.5f : 0.0f);
    }
    attach(commands, node, game->arena);
    set_field(commands, node, types.body_column, &body, sizeof(body));
    set_field(commands, node, types.sprite_column, &sprite, sizeof(sprite));
}

static void _fire_pistol(game_t *game, nodes::node_t pistol, const bodies_t &bodies, float32_t delta)
{
    using namespace nodes;
    pistol_t *weapon = (pistol_t *)data(&game->tree, pistol);
    player_t *player = _player(game);
    weapon->cooldown -= delta;
    if (weapon->cooldown > 0.0f)
    {
        return;
    }
    // the nearest enemy in range, by a walk over the body rows: a thousand distances a shot
    vector2_t origin = _body(game, game->player)->position;
    float32_t best = weapon->range;
    uint32_t target = UINT32_MAX;
    for (uint32_t row = 0; row < bodies.count; row++)
    {
        if (!_is(bodies.owner_types, row, game->types.enemy))
        {
            continue;
        }
        float32_t distance = _length(bodies.rows[row].position - origin);
        if (distance < best)
        {
            best = distance;
            target = row;
        }
    }
    if (target == UINT32_MAX)
    {
        return;
    }
    weapon->cooldown = 1.0f / (weapon->rate * player->fire_rate_scale * (player->rapid > 0.0f ? RAPID_SCALE : 1.0f));
    vector2_t direction = _normalized(bodies.rows[target].position - origin);
    spawn_t bullet = {SPAWN_BULLET, origin, direction * weapon->bullet_speed, weapon->damage * player->damage_scale, weapon->range / weapon->bullet_speed + 0.2f, BULLET_ROUND, 0};
    _spawn(game, bullet); // made after the frame's walks: the body view is in use
    _play(game, game->sound_shoot);
}

// The daggers leave together, and the pattern is where they point: all of them the way the throw
// is aimed, a fan about that way, or evenly all around. Only the *direction* of the aim matters
// here - `game->aim` is a world direction the loop worked out from the pointer, and where it is
// nothing (a pad, a headless run, a pointer outside the window) the throw goes at the nearest
// enemy, which is what the pistol does and what a game with no mouse has to do.
static void _throw_daggers(game_t *game, nodes::node_t thrower, const bodies_t &bodies, float32_t delta)
{
    using namespace nodes;
    thrower_t *weapon = (thrower_t *)data(&game->tree, thrower);
    player_t *player = _player(game);
    weapon->cooldown -= delta;
    if (weapon->cooldown > 0.0f)
    {
        return;
    }
    vector2_t origin = _body(game, game->player)->position;
    vector2_t aim = game->aim;
    if (aim.x == 0.0f && aim.y == 0.0f)
    {
        float32_t best = weapon->range * 1.5f;
        for (uint32_t row = 0; row < bodies.count; row++)
        {
            if (!_is(bodies.owner_types, row, game->types.enemy))
            {
                continue;
            }
            float32_t distance = _length(bodies.rows[row].position - origin);
            if (distance < best)
            {
                best = distance;
                aim = _normalized(bodies.rows[row].position - origin);
            }
        }
    }
    if (aim.x == 0.0f && aim.y == 0.0f)
    {
        aim = player->facing_left ? vector2_t{-1.0f, 0.0f} : vector2_t{1.0f, 0.0f};
    }
    weapon->cooldown = 1.0f / maximum(weapon->rate * (player->rapid > 0.0f ? RAPID_SCALE : 1.0f), 0.01f);
    float32_t heading = atan2f(aim.y, aim.x);
    float32_t damage = weapon->damage * player->damage_scale;
    float32_t life = weapon->range / weapon->speed;
    for (uint32_t index = 0; index < weapon->count; index++)
    {
        float32_t angle = heading;
        vector2_t across = {0.0f, 0.0f};
        if (weapon->pattern == THROW_RING)
        {
            angle = heading + TAU * (float32_t)index / (float32_t)weapon->count;
        }
        else if (weapon->pattern == THROW_FAN)
        {
            angle = heading + ((float32_t)index - (float32_t)(weapon->count - 1) * 0.5f) * DAGGER_FAN_STEP;
        }
        else
        {
            // a line: the daggers fly the same way, side by side across it
            float32_t offset = ((float32_t)index - (float32_t)(weapon->count - 1) * 0.5f) * DAGGER_VOLLEY_GAP;
            across = vector2_t{-sinf(heading), cosf(heading)} * offset;
        }
        vector2_t direction = {cosf(angle), sinf(angle)};
        spawn_t dagger = {SPAWN_BULLET, origin + across, direction * weapon->speed, damage, life, BULLET_DAGGER, weapon->pierce};
        _spawn(game, dagger);
    }
    _play(game, game->sound_shoot);
}

static void _drop_gem(game_t *game, vector2_t position, uint32_t value)
{
    spawn_t gem = {SPAWN_GEM, position, {0, 0}, 0.0f, 0.0f, value};
    _spawn(game, gem);
}

static void _drop_pickup(game_t *game, vector2_t position, uint32_t kind)
{
    spawn_t pickup = {SPAWN_PICKUP, position, {0, 0}, 0.0f, PICKUP_LIFE, kind};
    _spawn(game, pickup);
}

// the frame's deferred creates, once no walk over the body view is in progress
static void _make_spawns(game_t *game)
{
    nodes::apply(&game->tree, &game->spawns);
}

// three distinct choices of what is still under its limit, dealt under the seed; false once every
// upgrade has been taken as often as it may be, which is the pacing's ceiling
static bool _offer_upgrades(game_t *game)
{
    const player_t *player = _player(game);
    uint32_t deck[UPGRADE_COUNT];
    uint32_t available = 0;
    for (uint32_t upgrade = 0; upgrade < UPGRADE_COUNT; upgrade++)
    {
        const upgrade_info_t &info = UPGRADES[upgrade];
        bool room = player->upgrades[upgrade] < info.limit;
        bool owned = info.needs == UPGRADE_NONE || player->upgrades[info.needs] > 0;
        bool free_of = info.excludes == UPGRADE_NONE || player->upgrades[info.excludes] == 0;
        if (room && owned && free_of)
        {
            deck[available++] = upgrade;
        }
    }
    game->offered_count = available < UPGRADE_CHOICES ? available : UPGRADE_CHOICES;
    for (uint32_t index = 0; index < game->offered_count; index++)
    {
        uint32_t pick = index + (uint32_t)random_range(&game->random, 0, (int32_t)(available - index - 1));
        uint32_t swap = deck[index];
        deck[index] = deck[pick];
        deck[pick] = swap;
        game->offered[index] = deck[index];
    }
    return game->offered_count > 0;
}

static nodes::node_t _thrower_of(game_t *game)
{
    return nodes::child_named(&game->tree, game->player, "thrower");
}

// the first dagger is the weapon arriving - a node cloned in under the player, like the orbit -
// and every one after it is one more dagger in the same throw
static void _add_dagger(game_t *game)
{
    using namespace nodes;
    node_t thrower = _thrower_of(game);
    if (!valid(&game->tree, thrower))
    {
        clone(&game->templates, game->thrower_template, &game->tree, game->player);
        return;
    }
    ((thrower_t *)data(&game->tree, thrower))->count++;
}

// a modifier acts on the weapon's node, so a modifier for a weapon that is not there does nothing -
// which cannot happen, `needs` being what the deck is filtered by
static void _modify_orbit(game_t *game, float32_t damage, float32_t speed, float32_t radius)
{
    using namespace nodes;
    node_t node = _orbit_of(game);
    if (!valid(&game->tree, node))
    {
        return;
    }
    orbit_t *orbit = (orbit_t *)data(&game->tree, node);
    orbit->damage *= damage;
    orbit->angular_speed *= speed;
    orbit->radius *= radius;
}

static void _apply_upgrade(game_t *game, uint32_t upgrade)
{
    using namespace nodes;
    player_t *player = _player(game);
    if (upgrade < UPGRADE_COUNT)
    {
        player->upgrades[upgrade]++;
    }
    switch (upgrade)
    {
    case UPGRADE_FIRE_RATE:
        player->fire_rate_scale *= 1.2f;
        break;
    case UPGRADE_DAMAGE:
        player->damage_scale *= 1.25f;
        break;
    case UPGRADE_SPEED:
        player->speed *= 1.1f;
        break;
    case UPGRADE_PICKUP:
        player->pickup_radius *= 1.35f;
        break;
    case UPGRADE_BLADE:
        _add_blade(game);
        break;
    case UPGRADE_BLADE_DAMAGE:
        _modify_orbit(game, 1.3f, 1.0f, 1.0f);
        break;
    case UPGRADE_BLADE_SPEED:
        _modify_orbit(game, 1.0f, 1.25f, 1.08f);
        break;
    case UPGRADE_DAGGER:
        _add_dagger(game);
        break;
    case UPGRADE_DAGGER_DAMAGE:
    case UPGRADE_DAGGER_RATE:
    case UPGRADE_DAGGER_PIERCE:
    case UPGRADE_DAGGER_FAN:
    case UPGRADE_DAGGER_RING:
    {
        node_t node = _thrower_of(game);
        if (!valid(&game->tree, node))
        {
            break;
        }
        thrower_t *thrower = (thrower_t *)data(&game->tree, node);
        if (upgrade == UPGRADE_DAGGER_DAMAGE)
        {
            thrower->damage *= 1.3f;
        }
        else if (upgrade == UPGRADE_DAGGER_RATE)
        {
            thrower->rate *= 1.25f;
        }
        else if (upgrade == UPGRADE_DAGGER_PIERCE)
        {
            thrower->pierce++;
        }
        else
        {
            thrower->pattern = upgrade == UPGRADE_DAGGER_FAN ? THROW_FAN : THROW_RING;
        }
        break;
    }
    case UPGRADE_HEALTH:
    default:
        player->maximum_health += 20.0f;
        player->health = player->maximum_health;
        break;
    }
}

// what a pickup does when the player walks over it; called inside the walk over the body view,
// so nothing here creates - the crate opens the level-up's dialog and the magnet flips a flag
static void _collect(game_t *game, uint32_t kind, vector2_t position, const bodies_t &bodies)
{
    using namespace nodes;
    player_t *player = _player(game);
    if (kind == PICKUP_AXE)
    {
        // the swarm only: a boss is what a run is asked to fight, and a pickup off the floor must
        // not be the answer to it
        hit_t hit = {game, bodies, 0, AXE_DAMAGE * player->damage_scale, false, true, {}, {}};
        _grid_query(game, bodies.rows, position, AXE_RADIUS, _blade_visit, &hit);
    }
    else if (kind == PICKUP_RIFLE)
    {
        player->rapid = RAPID_SECONDS;
    }
    else if (kind == PICKUP_MAGNET)
    {
        view_t gems = view(&game->tree, game->types.gem);
        for (uint32_t row = 0; row < gems.count; row++)
        {
            ((gem_t *)((uint8_t *)gems.data + (size_t)row * gems.stride))->magnet = true;
        }
    }
    else if (_offer_upgrades(game))
    {
        game->choosing = true;
    }
    else
    {
        player->health = player->maximum_health; // nothing left to offer: a crate heals instead, which needs every limit in the table to be finite and reached
    }
}

// ---- the ground chunks: built on a worker in a scratch tree, cloned in at the frame boundary --------

static void _build_chunk_job(void *user_data, uint32_t worker_index)
{
    PYCO_UNUSED(worker_index);
    using namespace nodes;
    chunk_job_t *job = (chunk_job_t *)user_data;
    tree_init(&job->tree, job->allocator);
    _register_types(&job->tree, &job->types);
    random_t random = {};
    random_seed(&random, job->seed);
    node_t root = create(&job->tree, job->types.chunk);
    *(chunk_t *)data(&job->tree, root) = {job->x, job->y};
    transform2(&job->tree, root)->position = {(float32_t)job->x * CHUNK_SIZE, (float32_t)job->y * CHUNK_SIZE};
    node_t tiles[CHUNK_TILES * CHUNK_TILES];
    create(&job->tree, job->types.ground, CHUNK_TILES * CHUNK_TILES, tiles);
    for (uint32_t tile_y = 0; tile_y < CHUNK_TILES; tile_y++)
    {
        for (uint32_t tile_x = 0; tile_x < CHUNK_TILES; tile_x++)
        {
            node_t tile = tiles[tile_y * CHUNK_TILES + tile_x];
            attach(&job->tree, tile, root);
            // mostly plain sand, some speckled, and now and then a decoration over its tile - the
            // pack draws a plant or a stone on transparency, so it is a second sprite, not a tile
            float32_t roll = random_float(&random);
            uint32_t variant = roll < 0.82f ? 0 : (roll < 0.94f ? 1 : 2);
            *(uint32_t *)data(&job->tree, tile) = variant;
            vector2_t local = {((float32_t)tile_x + 0.5f) * TILE, ((float32_t)tile_y + 0.5f) * TILE};
            transform2(&job->tree, tile)->position = local;
            sprite_t *sprite = (sprite_t *)aspect_field(&job->tree, tile, job->types.sprite, job->types.sprite_column);
            _set_cell(sprite, job->ground_cells[minimum(variant, job->ground_cell_count - 1)], LAYER_GROUND);
            if (random_float(&random) < 0.03f && job->decoration_cell_count > 0)
            {
                node_t decoration = create(&job->tree, job->types.ground);
                attach(&job->tree, decoration, root);
                *(uint32_t *)data(&job->tree, decoration) = 100 + (uint32_t)random_range(&random, 0, (int32_t)job->decoration_cell_count - 1);
                transform2(&job->tree, decoration)->position = local;
                _set_cell((sprite_t *)aspect_field(&job->tree, decoration, job->types.sprite, job->types.sprite_column), job->decoration_cells[*(uint32_t *)data(&job->tree, decoration) - 100], LAYER_DECORATION);
            }
        }
    }
    job->built = true;
}

static chunk_record_t *_find_chunk(game_t *game, int32_t x, int32_t y)
{
    for (uint32_t index = 0; index < game->chunks.length; index++)
    {
        if (game->chunks.data[index].x == x && game->chunks.data[index].y == y)
        {
            return &game->chunks.data[index];
        }
    }
    return nullptr;
}

static void _stream_chunks(game_t *game)
{
    using namespace nodes;
    vector2_t centre = _body(game, game->player)->position;
    int32_t centre_x = (int32_t)floorf(centre.x / CHUNK_SIZE);
    int32_t centre_y = (int32_t)floorf(centre.y / CHUNK_SIZE);
    // the ones that left the ring go, later - a chunk is a subtree and its root is its tag
    for (uint32_t index = 0; index < game->chunks.length;)
    {
        chunk_record_t *record = &game->chunks.data[index];
        if (abs(record->x - centre_x) > CHUNK_RING + 1 || abs(record->y - centre_y) > CHUNK_RING + 1)
        {
            destroy_later(&game->tree, record->node);
            list_remove_swap(&game->chunks, index);
        }
        else
        {
            index++;
        }
    }
    // the ones missing are built on workers, in trees of their own
    jobs::wait_group_t group = {};
    for (int32_t y = centre_y - CHUNK_RING; y <= centre_y + CHUNK_RING; y++)
    {
        for (int32_t x = centre_x - CHUNK_RING; x <= centre_x + CHUNK_RING; x++)
        {
            if (_find_chunk(game, x, y))
            {
                continue;
            }
            chunk_job_t *job = allocate_struct<chunk_job_t>(game->allocator);
            job->x = x;
            job->y = y;
            job->seed = hash_combine(hash_combine(game->seed, (uint64_t)(uint32_t)x), (uint64_t)(uint32_t)y);
            memcpy(job->ground_cells, game->ground_cells, sizeof(job->ground_cells));
            job->ground_cell_count = game->ground_cell_count;
            memcpy(job->decoration_cells, game->decoration_cells, sizeof(job->decoration_cells));
            job->decoration_cell_count = game->decoration_cell_count;
            job->allocator = game->allocator;
            list_push(&game->chunk_jobs, job);
            list_push(&game->chunks, chunk_record_t{x, y, {}}); // claimed, so the same chunk is not built twice
            if (!jobs::run(game->jobs, {_build_chunk_job, job}, &group))
            {
                _build_chunk_job(job, 0); // no room in the queue: built here, which is only slower
            }
        }
    }
    jobs::wait(game->jobs, &group);
    // the frame boundary: every built chunk cloned into the live tree by the one writer
    for (uint32_t index = 0; index < game->chunk_jobs.length; index++)
    {
        chunk_job_t *job = game->chunk_jobs.data[index];
        node_t root = first_root(&job->tree);
        node_t placed = clone(&job->tree, root, &game->tree, game->arena);
        chunk_record_t *record = _find_chunk(game, job->x, job->y);
        if (record)
        {
            record->node = placed;
        }
        tree_free(&job->tree);
        free(game->allocator, job, sizeof(chunk_job_t));
    }
    list_clear(&game->chunk_jobs);
}

// ---- the poses: the plane's transform, and the sprites of what moved ----------------------------

static void _propagate_poses(game_t *game)
{
    using namespace nodes;
    // the orbit follows the player: its local is the player's position, written by the game
    node_t orbit = _orbit_of(game);
    if (valid(&game->tree, orbit))
    {
        transform2(&game->tree, orbit)->position = _body(game, game->player)->position;
    }
    update_transforms2(&game->tree);
    // a posed node that is drawn: its sprite sits where its transform put it - only the movers, since a sprite
    // nothing moved is where the last update left it (a chunk cloned in is new, so all of it moves once)
    uint32_t moved_count = 0;
    const node_t *moved = changed_transforms2(&game->tree, &moved_count);
    for (uint32_t index = 0; index < moved_count; index++)
    {
        sprite_t *sprite = (sprite_t *)aspect_field(&game->tree, moved[index], game->types.sprite, game->types.sprite_column);
        if (sprite)
        {
            sprite->position = _world_position(game, moved[index]);
        }
    }
}

// ---- one step of the simulation -----------------------------------------------------------------

static void _step(game_t *game, float32_t delta, vector2_t input, bool benchmark)
{
    using namespace nodes;
    tree_t *tree = &game->tree;
    player_t *player = _player(game);
    if (game->choosing || game->paused || game->over)
    {
        return;
    }
    game->clock += delta;
    float64_t mark = now();

    // the body rows, this frame's grid over them
    aspect_view_t bodies = aspect_view(tree, game->types.body);
    body_t *body = (body_t *)bodies.columns[0];
    bodies_t joined = _bodies(game, bodies);
    _build_grid(game, bodies);
    game->cost_grid += now() - mark;
    mark = now();

    // the player's own velocity, from the input
    body_t *player_body = _body(game, game->player);
    player_body->velocity = _normalized(input) * player->speed;
    if (input.x != 0.0f)
    {
        player->facing_left = input.x < 0.0f;
    }

    // the chase and the separation on the workers: each row writes its own velocity
    chase_t chase = {game, joined, player_body->position, delta};
    jobs::parallel_for(game->jobs, bodies.count, 256, _chase_range, &chase);
    game->cost_chase += now() - mark;
    mark = now();
    jobs::parallel_for(game->jobs, bodies.count, 256, _separate_range, &chase);
    game->cost_separation += now() - mark;
    mark = now();

    // integrate, and put every moving sprite where its body went
    for (uint32_t row = 0; row < bodies.count; row++)
    {
        body[row].position += body[row].velocity * delta;
        sprite_t *sprite = (sprite_t *)aspect_field(tree, bodies.handles[row], game->types.sprite, game->types.sprite_column);
        if (sprite)
        {
            sprite->position = body[row].position;
        }
    }
    player->invulnerable = maximum(player->invulnerable - delta, 0.0f);
    player->rapid = maximum(player->rapid - delta, 0.0f);
    player->phase += _length(player_body->velocity) > 1.0f ? delta * 9.0f : 0.0f;
    game->cost_integrate += now() - mark;
    mark = now();

    // the weapons: the pistol fires at the nearest, the blades spin and cut what they overlap
    for (node_t weapon = first_child(tree, game->player); valid(tree, weapon); weapon = next_sibling(tree, weapon))
    {
        if (type_of(tree, weapon).index == game->types.pistol.index)
        {
            _fire_pistol(game, weapon, joined, delta);
        }
        else if (type_of(tree, weapon).index == game->types.thrower.index)
        {
            _throw_daggers(game, weapon, joined, delta);
        }
        else if (type_of(tree, weapon).index == game->types.orbit.index)
        {
            orbit_t *orbit = (orbit_t *)data(tree, weapon);
            orbit->angle += orbit->angular_speed * delta;
            transform2(tree, weapon)->rotation = orbit->angle;
            for (node_t blade = first_child(tree, weapon); valid(tree, blade); blade = next_sibling(tree, blade))
            {
                float32_t offset = ((const blade_t *)data_const(tree, blade))->offset;
                transform2_t *local = transform2(tree, blade);
                local->position = {cosf(offset) * orbit->radius, sinf(offset) * orbit->radius};
                local->rotation = offset + PI * 0.5f; // along the circle; the orbit's turn is its parent's
                // what it cuts is asked at where it was drawn last frame - the transforms are updated below
                hit_t hit = {game, joined, 0, orbit->damage * player->damage_scale * delta, false, false, {}, {}};
                _grid_query(game, body, _world_position(game, blade), 13.0f, _blade_visit, &hit);
            }
        }
    }
    game->cost_weapons += now() - mark;
    mark = now();

    // the hits: bullets into enemies, enemies into the player, gems to the player
    bool hurt = false;
    for (uint32_t row = 0; row < bodies.count; row++)
    {
        if (_is(bodies.owner_types, row, game->types.bullet))
        {
            bullet_t *bullet = (bullet_t *)data(tree, bodies.handles[row]);
            bullet->life -= delta;
            hit_t hit = {game, joined, row, bullet->damage, false, false, bullet->skipped, {}};
            _grid_query(game, body, body[row].position, body[row].radius + 8.0f, _bullet_visit, &hit);
            // a dagger goes through what it cuts: the pierce is what it has left, and the one it
            // just cut is passed over while it is still flying out of it - measured in enemies and
            // not in seconds, so a dagger's reach is the same however fast the frames come
            if (hit.hit)
            {
                bullet->skipped = hit.cut;
                if (bullet->pierce > 0)
                {
                    bullet->pierce--;
                    hit.hit = false;
                }
            }
            if (hit.hit || bullet->life <= 0.0f)
            {
                destroy_later(tree, bodies.handles[row]);
            }
        }
        else if (_is(bodies.owner_types, row, game->types.enemy))
        {
            enemy_t *enemy = (enemy_t *)data(tree, bodies.handles[row]);
            enemy->hit_flash = maximum(enemy->hit_flash - delta, 0.0f);
            enemy->phase += delta * 8.0f;
            float32_t distance = _length(body[row].position - player_body->position);
            if (distance < body[row].radius + player_body->radius && player->invulnerable <= 0.0f && !benchmark)
            {
                player->health -= enemy->damage;
                player->invulnerable = 0.5f;
                hurt = true;
            }
            if (enemy->health <= 0.0f)
            {
                if (enemy->rank != RANK_ENEMY)
                {
                    // a ring of gems rather than one, so a kill this size reads as one on the field,
                    // a crate beside it, and a pickup; the final boss's death is the win
                    for (uint32_t gem_index = 0; gem_index < BOSS_GEMS; gem_index++)
                    {
                        _drop_gem(game, _on_ring(body[row].position, TAU * (float32_t)gem_index / (float32_t)BOSS_GEMS, 14.0f), BOSS_GEM_VALUE);
                    }
                    _drop_pickup(game, body[row].position + vector2_t{-12.0f, 0.0f}, PICKUP_CRATE);
                    _drop_pickup(game, body[row].position + vector2_t{12.0f, 0.0f}, (uint32_t)random_range(&game->random, 0, (int32_t)PICKUP_CRATE - 1));
                    if (enemy->rank == RANK_FINAL)
                    {
                        game->over = true;
                        game->won = true;
                    }
                }
                else
                {
                    _drop_gem(game, body[row].position, enemy->xp);
                    if (random_float(&game->random) < PICKUP_CHANCE)
                    {
                        _drop_pickup(game, body[row].position, (uint32_t)random_range(&game->random, 0, (int32_t)PICKUP_CRATE - 1));
                    }
                }
                player->kills++;
                game->enemies_alive--;
                destroy_later(tree, bodies.handles[row]);
                _play(game, game->sound_explosion);
            }
            else if (distance > DESPAWN_RADIUS)
            {
                // fallen far behind: recycled to the ring ahead, so the pressure never thins out
                float32_t angle = random_float(&game->random) * TAU;
                body[row].position = player_body->position + vector2_t{cosf(angle), sinf(angle)} * SPAWN_RADIUS;
            }
            // the walk cycle, and the flash
            sprite_t *sprite = _sprite(game, bodies.handles[row]);
            uint32_t frame = ((uint32_t)enemy->phase) % 3;
            _set_cell(sprite, game->kind_cells[enemy->kind][frame], LAYER_ENEMY);
            sprite->size = sprite->size * enemy->scale;
            sprite->flip = body[row].velocity.x < 0.0f;
            sprite->tint = enemy->hit_flash > 0.0f ? color_t{1.0f, 0.35f, 0.35f, 1.0f} : color_t{1, 1, 1, 1};
        }
        else if (_is(bodies.owner_types, row, game->types.gem))
        {
            gem_t *gem = (gem_t *)data(tree, bodies.handles[row]);
            vector2_t toward = player_body->position - body[row].position;
            float32_t distance = _length(toward);
            if (distance < player->pickup_radius)
            {
                gem->magnet = true;
            }
            body[row].velocity = gem->magnet ? _normalized(toward) * 260.0f : vector2_t{0, 0};
            if (distance < player_body->radius + 2.0f)
            {
                player->xp += gem->value;
                destroy_later(tree, bodies.handles[row]);
                _play(game, game->sound_coin);
            }
        }
        else if (_is(bodies.owner_types, row, game->types.pickup))
        {
            pickup_t *pickup = (pickup_t *)data(tree, bodies.handles[row]);
            pickup->life -= delta;
            sprite_t *sprite = _sprite(game, bodies.handles[row]);
            sprite->tint = pickup->life < 6.0f && fmodf(pickup->life, 0.4f) < 0.2f ? color_t{1, 1, 1, 0.35f} : color_t{1, 1, 1, 1}; // fading: a blink
            if (_length(body[row].position - player_body->position) < player_body->radius + body[row].radius + 3.0f)
            {
                _collect(game, pickup->kind, body[row].position, joined);
                destroy_later(tree, bodies.handles[row]);
                _play(game, game->sound_select);
            }
            else if (pickup->life <= 0.0f)
            {
                destroy_later(tree, bodies.handles[row]);
            }
        }
    }
    _make_spawns(game); // the walks are over: the bullets, the gems and the pickups the systems asked for
    if (hurt)
    {
        _play(game, game->sound_hurt);
    }
    // the player's own sprite
    {
        sprite_t *sprite = _sprite(game, game->player);
        uint32_t frame = _length(player_body->velocity) > 1.0f ? 1 + ((uint32_t)player->phase) % 2 : 0;
        _set_cell(sprite, game->player_cells[frame], LAYER_PLAYER);
        sprite->flip = player->facing_left;
        sprite->tint = player->invulnerable > 0.0f && fmodf(player->invulnerable, 0.1f) < 0.05f ? color_t{1, 1, 1, 0.35f} : color_t{1, 1, 1, 1};
    }
    game->cost_hits += now() - mark;
    mark = now();

    // the spawner, three channels over one clock. The trickle: a rate that climbs with the clock
    // without a ceiling worth the name, kinds that arrive by the minute, one at a time anywhere on
    // the ring. The waves: on every half minute a burst of one kind - the newer kinds the more the
    // clock has run - bigger each time, arriving as a crescent from one direction and, later, from
    // two, so that the pressure comes in surges over the slope. The bosses: on every second minute
    // a group, one boss and then two, each group's health above the last; the group due at
    // WIN_SECONDS is the final boss alone, and no group follows it - the win is killing it, with
    // the trickle and the waves running the whole time. The waves and the groups are due by the
    // clock and not by timers of their own, so a run under a seed is the same run whatever the
    // frame rate did, and a clock moved by hand (the selftest's) is caught up one wave a frame.
    if (!benchmark)
    {
        spawner_t *spawner = (spawner_t *)data(tree, game->spawner);
        float32_t minutes = game->clock / 60.0f;
        float32_t interval = maximum(TRICKLE_START / (1.0f + minutes * TRICKLE_CLIMB + minutes * minutes * TRICKLE_ACCEL), TRICKLE_FLOOR);
        spawner->timer -= delta;
        while (spawner->timer <= 0.0f && game->enemies_alive < MAXIMUM_ENEMIES)
        {
            spawner->timer += interval;
            _spawn_enemy(game, _roll_kind(game, minutes, 0.0f), _on_ring(player_body->position, random_float(&game->random) * TAU, SPAWN_RADIUS));
            spawner->spawned++;
        }
        if (game->clock >= (float32_t)(spawner->wave + 1) * WAVE_INTERVAL)
        {
            spawner->wave++;
            uint32_t size = WAVE_BASE + WAVE_GROWTH * spawner->wave;
            uint32_t arcs = 1 + spawner->wave / WAVE_ARC_EVERY;
            uint32_t kind = _roll_kind(game, minutes, minutes * 0.5f);
            for (uint32_t arc = 0; arc < arcs; arc++)
            {
                float32_t heading = random_float(&game->random) * TAU;
                for (uint32_t index = 0; index < size / arcs && game->enemies_alive < MAXIMUM_ENEMIES; index++)
                {
                    float32_t angle = heading + (random_float(&game->random) - 0.5f) * WAVE_SPREAD;
                    _spawn_enemy(game, kind, _on_ring(player_body->position, angle, SPAWN_RADIUS + random_float(&game->random) * 40.0f));
                    spawner->spawned++;
                }
            }
        }
        if (!spawner->final_spawned && game->clock >= (float32_t)(spawner->boss_groups + 1) * BOSS_INTERVAL)
        {
            uint32_t group = spawner->boss_groups++;
            spawner->final_spawned = _boss_group_is_final(group);
            uint32_t count = spawner->final_spawned ? 1 : _boss_count(group);
            float32_t heading = random_float(&game->random) * TAU;
            for (uint32_t index = 0; index < count; index++)
            {
                _spawn_boss(game, group, _on_ring(player_body->position, heading + TAU * (float32_t)index / (float32_t)count, SPAWN_RADIUS));
                spawner->spawned++;
            }
        }
    }

    // the level-up and the end, decided after the frame's hits
    if (player->xp >= player->xp_next && !game->over)
    {
        player->level++;
        player->xp -= player->xp_next;
        // Each level further than the last, and the growth is what the pacing turns on: the
        // square alone (`6 + L*L + 2L`) walled at the very minutes the enemies are worst, and a
        // constant climb alone rained levels early and made a walkover of the first five minutes.
        // Half a square over a line keeps the early pace this game opened with - a level every
        // twenty seconds or so - and goes on handing one out every half minute at the end.
        player->xp_next = 5 + 5 * player->level + player->level * player->level / 2;
        if (_offer_upgrades(game))
        {
            game->choosing = true;
            _play(game, game->sound_select);
        }
        else
        {
            player->health = player->maximum_health; // the same fallback as a crate's: nothing left to offer
        }
    }
    if (player->health <= 0.0f && !player->dead)
    {
        player->dead = true;
        player->health = 0.0f;
        game->over = true;
        _play(game, game->sound_lose);
    }

    // the posed things, and the ground under the player's feet - the deferred deaths last
    _propagate_poses(game);
    game->cost_pose += now() - mark;
    _stream_chunks(game);
    flush(tree);
}

// ---- the sprites into records, per sheet, in layer order ------------------------------------------

struct records_t
{
    survivors_shader::record_t *records;
    uint32_t first[SHEET_COUNT];
    uint32_t count[SHEET_COUNT];
    uint32_t total;
};

static records_t _build_records(game_t *game)
{
    using namespace nodes;
    records_t result = {};
    aspect_view_t sprites = aspect_view(&game->tree, game->types.sprite);
    const sprite_t *sprite = (const sprite_t *)sprites.columns[0];
    uint32_t total = minimum(sprites.count, RECORD_CAPACITY);
    // a counting sort by (sheet, layer), so one draw per sheet with its layers in order
    uint32_t buckets[SHEET_COUNT * LAYER_COUNT + 1] = {};
    for (uint32_t row = 0; row < total; row++)
    {
        buckets[sprite[row].sheet * LAYER_COUNT + sprite[row].layer + 1]++;
    }
    for (uint32_t bucket = 0; bucket < SHEET_COUNT * LAYER_COUNT; bucket++)
    {
        buckets[bucket + 1] += buckets[bucket];
    }
    for (uint32_t sheet = 0; sheet < SHEET_COUNT; sheet++)
    {
        result.first[sheet] = buckets[sheet * LAYER_COUNT];
        result.count[sheet] = buckets[(sheet + 1) * LAYER_COUNT] - buckets[sheet * LAYER_COUNT];
    }
    result.records = allocate_array<survivors_shader::record_t>(allocator_temporary(), maximum(total, 1u));
    uint32_t cursor[SHEET_COUNT * LAYER_COUNT];
    memcpy(cursor, buckets, sizeof(cursor));
    for (uint32_t row = 0; row < total; row++)
    {
        const sprite_t &source = sprite[row];
        survivors_shader::record_t *record = &result.records[cursor[source.sheet * LAYER_COUNT + source.layer]++];
        record->position = source.position;
        record->size = source.size;
        record->uv = source.flip ? vector4_t{source.uv.x + source.uv.z, source.uv.y, -source.uv.z, source.uv.w} : source.uv;
        record->tint = {source.tint.r, source.tint.g, source.tint.b, source.tint.a};
        record->rotation = source.rotation;
    }
    result.total = total;
    return result;
}

// ---- the HUD and the dialogs -----------------------------------------------------------------------

struct hud_t
{
    bool restart;      // Restart was pressed this frame
    bool resume;       // Resume was pressed on the pause dialog
    uint32_t chose;    // an upgrade row was chosen this frame, else UINT32_MAX
    bool levelup_open; // the dialogs, as this frame declared them
    bool gameover_open;
    bool pause_open;
    bool boss_bar; // the boss's bar was drawn this frame
};

static hud_t _declare_interface(ui::builder_t frame, game_t *game, bool stage_levelup, bool stage_gameover, bool stage_pause)
{
    using namespace ui;
    hud_t result = {false, false, UINT32_MAX, false, false, false, false};
    player_t *player = _player(game);
    const spawner_t *spawner = (const spawner_t *)nodes::data_const(&game->tree, game->spawner);
    boss_view_t bosses = _boss_on_field(game);
    begin_box(frame, {.width = grow(), .height = grow(), .padding = edges(14.0f)});
    begin_box(frame, {.width = grow(), .direction = direction_t::row, .align_y = alignment_t::start});
    game::begin_panel(frame, {.id = "vitals", .width = fixed(250.0f), .gap = points(6.0f), .padding = edges(10.0f)});
    game::label(frame, "Survivor", {.style = "game.text.title"});
    game::bar(frame, player->health / maximum(player->maximum_health, 1.0f), {.id = "health", .width = grow(), .pulse_below = 0.3f});
    game::progress(frame, (float32_t)player->xp / (float32_t)maximum(player->xp_next, 1u), {.id = "xp", .width = grow(), .no_ghost = true});
    begin_box(frame, {.width = grow(), .direction = direction_t::row, .gap = points(10.0f)});
    game::label(frame, format(frame, "level %u", player->level));
    spacer(frame);
    game::counter(frame, (int64_t)player->kills, {.id = "kills", .suffix = " kills"});
    end_box(frame);
    // what the build is, from the weapon nodes rather than from the tally of what was taken - the
    // tree is the model, and a line that could disagree with it would be a second copy of it
    {
        nodes::node_t orbit = _orbit_of(game);
        nodes::node_t thrower = _thrower_of(game);
        const char *build = nullptr;
        if (nodes::valid(&game->tree, orbit))
        {
            build = format(frame, "blades x%u", nodes::child_count(&game->tree, orbit));
        }
        if (nodes::valid(&game->tree, thrower))
        {
            uint32_t daggers = ((const thrower_t *)nodes::data_const(&game->tree, thrower))->count;
            build = build ? format(frame, "%s   daggers x%u", build, daggers) : format(frame, "daggers x%u", daggers);
        }
        if (build)
        {
            game::label(frame, build);
        }
    }
    if (player->rapid > 0.0f)
    {
        game::label(frame, format(frame, "rapid fire %.0f s", (float64_t)player->rapid));
    }
    game::end_panel(frame);
    spacer(frame);
    // the boss's bar, while one is on the field: the highest-ranked and then the biggest of them
    if (bosses.count > 0)
    {
        const enemy_t *boss = (const enemy_t *)nodes::data_const(&game->tree, bosses.node);
        game::begin_panel(frame, {.id = "boss", .width = fixed(320.0f), .gap = points(6.0f), .padding = edges(10.0f), .align_x = alignment_t::center});
        const char *title = bosses.rank == RANK_FINAL ? BOSS_FINAL_NAME : (bosses.count > 1 ? format(frame, "%s x%u", BOSS_NAME, bosses.count) : BOSS_NAME);
        game::label(frame, title, {.style = "game.text.title"});
        game::bar(frame, boss->health / maximum(boss->maximum_health, 1.0f), {.id = "boss_health", .width = grow()});
        game::end_panel(frame);
        spacer(frame);
        result.boss_bar = true;
    }
    game::begin_panel(frame, {.id = "clock", .padding = edges(10.0f), .align_x = alignment_t::center});
    uint32_t seconds = (uint32_t)game->clock;
    game::label(frame, format(frame, "%u:%02u", seconds / 60, seconds % 60), {.style = "game.text.title"});
    game::label(frame, format(frame, "%u on the field", game->enemies_alive));
    game::label(frame, format(frame, "wave %u", spawner ? spawner->wave : 0));
    game::end_panel(frame);
    end_box(frame);
    end_box(frame);

    // the level-up: three rows, the cursor on the first, south or Enter takes one
    if (game->choosing || stage_levelup)
    {
        if (!game::is_dialog_open(frame, "levelup"))
        {
            if (stage_levelup && !game->choosing)
            {
                _offer_upgrades(game); // staged: dealt here, since no threshold dealt them
            }
            game::open_dialog(frame, "levelup");
        }
    }
    game::event_t event = {};
    if (game::begin_dialog(frame, "levelup", &event, {.title = format(frame, "Level %u", player->level), .width = LEVELUP_WIDTH, .keep_on_escape = true}))
    {
        game::label(frame, "Choose one:", {.width = grow()});
        game::list_t list = game::begin_list(frame, {.id = "upgrades", .width = grow(), .wrap = true});
        uint64_t first_row = 0;
        for (uint32_t index = 0; index < game->offered_count; index++)
        {
            game::row(frame, &list, UPGRADES[game->offered[index]].name, {.detail = UPGRADES[game->offered[index]].detail});
            if (index == 0)
            {
                first_row = element_id(frame, last(frame));
            }
        }
        game::list_event_t chosen = game::end_list(frame, &list);
        if (first_row && !game->levelup_focused)
        {
            focus(frame, first_row, focus_reason_t::keyboard); // a menu arrives with its cursor on its first row
            game->levelup_focused = true;
        }
        result.levelup_open = true;
        if (chosen.chosen_this_frame && chosen.chosen < game->offered_count)
        {
            result.chose = game->offered[chosen.chosen];
            close_modal(frame);
        }
        game::end_dialog(frame);
    }
    else
    {
        game->levelup_focused = false;
    }

    // the pause: the person's own, with Resume on it so a pad reaches it without the key. It
    // keeps Escape like the other two - Escape is this game's quit, one meaning everywhere - so
    // the ways out are P, the pad's start button and the button itself
    bool wants_pause = game->paused || stage_pause;
    if (wants_pause && !game::is_dialog_open(frame, "pause"))
    {
        game::open_dialog(frame, "pause");
    }
    if (game::begin_dialog(frame, "pause", nullptr, {.title = "Paused", .width = 320.0f, .keep_on_escape = true}))
    {
        game::label(frame, format(frame, "%u:%02u survived, %u kills, level %u.", seconds / 60, seconds % 60, player->kills, player->level), {.width = grow(), .wrap = pyco::text::wrap_t::word});
        game::button_options_t resume = {};
        resume.id = "resume";
        resume.style = "game.button.primary";
        resume.width = grow();
        result.resume = game::button(frame, "Resume", resume).clicked;
        // the state is the truth and the layer follows it: a layer nobody closes is a layer that
        // stays up, and the second P is read after the frame, so it arrives as a `wants_pause`
        // that has gone false
        if (result.resume || !wants_pause)
        {
            close_modal(frame);
        }
        uint64_t button = element_id(frame, last(frame));
        if (button && !game->pause_focused)
        {
            focus(frame, button, focus_reason_t::keyboard);
            game->pause_focused = true;
        }
        result.pause_open = true;
        game::end_dialog(frame);
    }
    else
    {
        game->pause_focused = false;
    }

    // the end: what was survived, and Restart
    if (game->over || stage_gameover)
    {
        if (!game::is_dialog_open(frame, "gameover"))
        {
            game::open_dialog(frame, "gameover");
        }
    }
    if (game::begin_dialog(frame, "gameover", &event, {.title = game->won ? "You survived the night" : "You fell", .width = 360.0f, .keep_on_escape = true}))
    {
        uint32_t survived = (uint32_t)game->clock;
        game::label(frame, format(frame, "%u:%02u survived, %u kills, level %u.", survived / 60, survived % 60, player->kills, player->level), {.width = grow(), .wrap = pyco::text::wrap_t::word});
        game::button_options_t restart = {};
        restart.id = "restart";
        restart.style = "game.button.primary";
        restart.width = grow();
        if (game::button(frame, "Restart", restart).clicked)
        {
            result.restart = true;
            close_modal(frame);
        }
        uint64_t button = element_id(frame, last(frame));
        if (button && !game->gameover_focused)
        {
            focus(frame, button, focus_reason_t::keyboard);
            game->gameover_focused = true;
        }
        result.gameover_open = true;
        game::end_dialog(frame);
    }
    else
    {
        game->gameover_focused = false;
    }
    return result;
}

// ---- the selftest -------------------------------------------------------------------------------

static void _push_key(application::window_t window, application::key_t key, bool down)
{
    SDL_Event event = {};
    event.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    event.key.windowID = SDL_GetWindowID(application::sdl_window(window));
    event.key.scancode = (SDL_Scancode)key;
    event.key.down = down;
    SDL_PushEvent(&event);
}

struct selftest_t
{
    uint32_t checks, failures;
};

static void _check(selftest_t *test, bool ok, const char *what)
{
    test->checks++;
    if (!ok)
    {
        test->failures++;
        log_error("survivors selftest: %s", what);
    }
}

static uint32_t _count_type(game_t *game, nodes::type_t type)
{
    return nodes::count(&game->tree, type);
}

// What the frame reads besides the game's own state: the frame is a function `run` calls, so what
// was `main`'s is a struct's - the selftest's walk among it.
struct loop_t
{
    game_t *game;
    tracking_allocator_t *tracking;
    application::window_t window;
    ui::context_t panel;
    graphics::context_t gpu;
    graphics::pipeline_t pipeline;
    graphics::buffer_t vertex_buffer;
    graphics::buffer_t index_buffer;
    graphics::records_t records;
    graphics::sampler_t sampler;
    graphics::texture_t textures[SHEET_COUNT];
    bool headless;
    bool selftest;
    bool track_memory;
    bool scripted; // a run that is driven or counts frames: it says no pacing, and nothing pauses it
    bool stage_levelup, stage_gameover, stage_pause;
    float64_t pinned_time;
    const char *screenshot_path;
    uint64_t screenshot_frame;
    uint32_t close_after;
    uint64_t drawn; // frames of the loop: --time's pre-simulation polls are not frames anyone sees
    bool activity_known;
    application::activity_t activity; // the level the frame before saw
    bool stands_said;                 // the clock stood when the pacing and the display were last said
    bool stands_known;                // they have been said: the first frame of play is no edge and says them too
    selftest_t test;
    uint32_t step;
    uint32_t kills_seen;
    uint32_t bullets_seen;
    uint32_t gems_seen;
    float32_t tracked_distance;
    nodes::node_t tracked_enemy;
    uint32_t level_before;
    uint32_t chunks_before;
    int32_t chunk_x_before;
    uint32_t spawned_before;
    uint32_t gems_before_boss;
    uint32_t pickups_before_boss;
    float32_t paused_clock;
    // the node panel: the live tree's outline and a node's properties, on I, hidden by default
    bool inspecting;
    ui::nodes_outline_t outline;
    ui::properties_t properties;
    float32_t inspected_clock; // the selftest's: the clock when the panel opened
};

// The node panel over the live tree, at the window's right edge: the outline - renamed in place, nothing moved, since
// the game's own code is what places its nodes - and the active row's properties, every column by its kind and
// edited through the tree's doors. A reference's click reveals its target. True when its Close was pressed.
static bool _declare_nodes_panel(ui::builder_t frame, game_t *game, loop_t *loop)
{
    using namespace ui;
    const theme_t &tokens = theme(frame);
    begin_box(frame, {.id = "nodes panel place", .width = grow(), .height = grow(), .direction = direction_t::row, .align_x = alignment_t::end, .padding = edges(14.0f), .position = position_t::absolute});
    begin_box(frame, {.id = "nodes panel", .width = fixed(400.0f), .height = grow(), .gap = points(8.0f), .padding = edges(10.0f), .style = {.fill = solid(tokens.surface), .border = solid(tokens.border), .border_width = pixels(1.0f), .corner_radius = corners(tokens.corner_radius)}});
    begin_box(frame, {.width = grow(), .direction = direction_t::row, .align_y = alignment_t::center});
    ui::text(frame, "Nodes");
    spacer(frame);
    bool close = button(frame, "Close");
    end_box(frame);
    nodes_outline(frame, &game->tree, &loop->outline, {.height = 300.0f, .rename = true, .statistics = true}); // a rename is done by it; nothing else asked
    begin_box(frame, {.id = "nodes properties", .width = grow(), .height = grow(), .overflow = overflow_t::scroll_y, .scrollbars = true});
    nodes_properties_event_t edited = nodes_properties(frame, &game->tree, {handle_t{loop->outline.tree.active}}, &loop->properties, {.rename = true, .small = true});
    if (nodes::valid(&game->tree, edited.followed))
    {
        nodes_outline_reveal(&loop->outline, edited.followed);
    }
    end_box(frame);
    end_box(frame);
    end_box(frame);
    return close;
}

static void _frame(void *user_data)
{
    loop_t *loop = (loop_t *)user_data;
    game_t &game = *loop->game;
    tracking_allocator_t &tracking = *loop->tracking;
    application::window_t window = loop->window;
    ui::context_t panel = loop->panel;
    graphics::context_t gpu = loop->gpu;
    graphics::pipeline_t pipeline = loop->pipeline;
    graphics::buffer_t vertex_buffer = loop->vertex_buffer;
    graphics::buffer_t index_buffer = loop->index_buffer;
    graphics::records_t records = loop->records;
    graphics::sampler_t sampler = loop->sampler;
    graphics::texture_t(&textures)[SHEET_COUNT] = loop->textures;
    bool headless = loop->headless;
    bool selftest = loop->selftest;
    bool track_memory = loop->track_memory;
    bool &stage_levelup = loop->stage_levelup;
    bool &stage_gameover = loop->stage_gameover;
    bool &stage_pause = loop->stage_pause;
    float64_t pinned_time = loop->pinned_time;
    const char *screenshot_path = loop->screenshot_path;
    uint64_t screenshot_frame = loop->screenshot_frame;
    uint32_t close_after = loop->close_after;
    uint64_t &drawn = loop->drawn;
    selftest_t &test = loop->test;
    uint32_t &step = loop->step;
    uint32_t &kills_seen = loop->kills_seen;
    uint32_t &bullets_seen = loop->bullets_seen;
    uint32_t &gems_seen = loop->gems_seen;
    float32_t &tracked_distance = loop->tracked_distance;
    nodes::node_t &tracked_enemy = loop->tracked_enemy;
    uint32_t &level_before = loop->level_before;
    uint32_t &chunks_before = loop->chunks_before;
    int32_t &chunk_x_before = loop->chunk_x_before;
    uint32_t &spawned_before = loop->spawned_before;
    uint32_t &gems_before_boss = loop->gems_before_boss;
    uint32_t &pickups_before_boss = loop->pickups_before_boss;
    float32_t &paused_clock = loop->paused_clock;
    drawn++;
    if (track_memory)
    {
        tracking_next_frame(&tracking);
    }
    if (!ui::wants_keyboard(panel) && application::key_pressed(window, application::key_t::escape))
    {
        application::request_quit();
    }
    // the input: the keys, or the left stick
    vector2_t input = {0, 0};
    if (!selftest && !ui::wants_keyboard(panel))
    {
        input.x += application::key_down(window, application::key_t::d) || application::key_down(window, application::key_t::right) ? 1.0f : 0.0f;
        input.x -= application::key_down(window, application::key_t::a) || application::key_down(window, application::key_t::left) ? 1.0f : 0.0f;
        input.y += application::key_down(window, application::key_t::s) || application::key_down(window, application::key_t::down) ? 1.0f : 0.0f;
        input.y -= application::key_down(window, application::key_t::w) || application::key_down(window, application::key_t::up) ? 1.0f : 0.0f;
        for (uint32_t pad = 0; pad < application::gamepad_count() && input.x == 0.0f && input.y == 0.0f; pad++)
        {
            vector2_t stick = {application::gamepad_axis(application::gamepad_at(pad), application::gamepad_axis_t::left_stick_x), application::gamepad_axis(application::gamepad_at(pad), application::gamepad_axis_t::left_stick_y)};
            if (_length(stick) > 0.25f)
            {
                input = stick;
            }
        }
    }
    else if (selftest)
    {
        // walking, so the chunks stream and the player is not a sitting target - and back again,
        // over the gems the kills dropped
        input = (step / 150) % 2 == 0 ? vector2_t{0.3f, 0.1f} : vector2_t{-0.3f, -0.1f};
    }
    // Where the daggers are thrown: the right stick if a thumb is on it, else the pointer while
    // it is over the window. Only the *direction* is wanted, so the points-to-world scale cancels
    // out and the pointer's offset from the middle of the window is the whole answer - both are
    // measured y-down, which is the only convention that has to agree. Nothing here (a headless
    // run, a pad at rest with the pointer off the window) means the throw goes at the nearest
    // enemy, as the pistol does.
    game.aim = {};
    if (!headless)
    {
        for (uint32_t pad = 0; pad < application::gamepad_count() && game.aim.x == 0.0f && game.aim.y == 0.0f; pad++)
        {
            vector2_t stick = {application::gamepad_axis(application::gamepad_at(pad), application::gamepad_axis_t::right_stick_x), application::gamepad_axis(application::gamepad_at(pad), application::gamepad_axis_t::right_stick_y)};
            game.aim = _length(stick) > 0.25f ? _normalized(stick) : vector2_t{0, 0};
        }
        int32_t points_x = 0, points_y = 0;
        application::window_size(window, &points_x, &points_y);
        vector2_t pointer = application::mouse_position(window);
        if (game.aim.x == 0.0f && game.aim.y == 0.0f && pointer.x >= 0.0f && pointer.y >= 0.0f && pointer.x <= (float32_t)points_x && pointer.y <= (float32_t)points_y)
        {
            game.aim = _normalized(pointer - vector2_t{(float32_t)points_x * 0.5f, (float32_t)points_y * 0.5f});
        }
    }
    // a fixed step under --seed / --time / --selftest, the clamped real one otherwise
    float32_t delta = pinned_time > 0.0 || selftest ? FIXED_STEP : minimum(application::delta_time(), 0.05f);
    if (!loop->inspecting)
    {
        _step(&game, delta, input, false); // the node panel stands the clock: what it shows holds still
    }

    ui::builder_t frame = ui::begin(panel);
    hud_t hud = _declare_interface(frame, &game, stage_levelup, stage_gameover, stage_pause);
    bool close_panel = loop->inspecting && _declare_nodes_panel(frame, &game, loop);
    ui::end(frame);
    // I opens and closes the node panel, read after the frame as P is; its Close button closes it too
    if (close_panel || (!ui::wants_keyboard(panel) && application::key_pressed(window, application::key_t::i)))
    {
        loop->inspecting = !loop->inspecting;
    }
    if (hud.chose != UINT32_MAX)
    {
        _apply_upgrade(&game, hud.chose);
        game.choosing = false;
        stage_levelup = false;
    }
    if (hud.restart)
    {
        _reset(&game);
        stage_gameover = false;
    }
    if (hud.resume)
    {
        game.paused = false;
        stage_pause = false;
    }

    // P is the pause, and the pad's start button is its twin - the game loop's and not a
    // component's, since a HUD holds no keyboard for the chord to route to. Read **after**
    // the frame: `wants_keyboard` describes the resolve that has already run, so asked
    // before `ui::begin` it is last frame's answer. The gate is "nothing but the pause
    // dialog has the keyboard", because that dialog is the one thing P still has to reach -
    // a key must not pause while an upgrade is being chosen, and it must un-pause from
    // under the Resume button that holds the focus.
    bool pause_pressed = (!ui::wants_keyboard(panel) || game.paused) && application::key_pressed(window, application::key_t::p);
    for (uint32_t pad = 0; pad < application::gamepad_count() && !pause_pressed && (!ui::wants_gamepad(panel) || game.paused); pad++)
    {
        pause_pressed = application::gamepad_button_pressed(application::gamepad_at(pad), application::gamepad_button_t::start);
    }
    if (pause_pressed && !game.choosing && !game.over)
    {
        game.paused = !game.paused;
        stage_pause = false;
    }
    // **A game nobody is in front of is not being played**: the edge to background or to unseen
    // pauses it as P does, and it stays paused until Resume - being brought forward again is not
    // playing it. Asked of the level the loop decided, beside P. A scripted run is driven and not
    // played, and an edge under it is the OS's and nobody's.
    application::activity_t activity = application::activity();
    if (!loop->scripted && loop->activity_known && activity != loop->activity && activity != application::activity_t::foreground && !game.choosing && !game.over)
    {
        game.paused = true;
    }
    loop->activity = activity;
    loop->activity_known = true;
    // While the clock stands - paused, an upgrade being chosen, the game over - nothing on the field
    // moves and the interface asks for its own frames, so the loop waits for a reason at every
    // level; said here, as the state moves. The rule is the clock and not the word `paused`: a
    // level-up or the game over stands the same clock over the same still field. A scripted run is
    // continuous (decision 9). And the display is kept awake while the clock moves - a run played
    // with a pad is input the OS does not count as a person's - and let sleep while it stands; said
    // on the first frame of play as well, which is no edge. A scripted run asks for neither.
    bool stands = game.paused || game.choosing || game.over || loop->inspecting;
    if (!loop->scripted && (!loop->stands_known || stands != loop->stands_said))
    {
        if (stands)
        {
            application::set_pacing({.foreground = application::pacing_on_demand(), .background = application::pacing_on_demand(), .unseen = application::pacing_on_demand()});
        }
        else
        {
            application::set_pacing(application::pacing_table_t{}); // the library's own: the display's rate in front, thirty behind
        }
        application::keep_display_awake(!stands);
        loop->stands_said = stands;
        loop->stands_known = true;
    }

    if (selftest)
    {
        // a level-up outside the window that tests the dialog is answered at once, or the
        // simulation stands still behind a dialog nobody drives
        if (game.choosing && (step < 398 || step > 408))
        {
            _apply_upgrade(&game, game.offered[0]);
            game.choosing = false;
        }
        // the whole game, at a fixed step under the seed, one check per rule
        switch (step)
        {
        case 120:
            _check(&test, game.enemies_alive > 0, "no enemy spawned in two seconds");
            _check(&test, game.chunks.length > 0, "no ground chunk streamed in");
            {
                nodes::view_t enemies = nodes::view(&game.tree, game.types.enemy);
                if (enemies.count > 0)
                {
                    tracked_enemy = enemies.handles[enemies.count - 1];
                    tracked_distance = _length(_body(&game, tracked_enemy)->position - _body(&game, game.player)->position);
                }
            }
            break;
        case 135:
            if (nodes::valid(&game.tree, tracked_enemy))
            {
                // the player outruns a scorpion, so the distance is no measure: the enemy's velocity points at the player
                body_t *enemy_body = _body(&game, tracked_enemy);
                vector2_t toward = _body(&game, game.player)->position - enemy_body->position;
                _check(&test, toward.x * enemy_body->velocity.x + toward.y * enemy_body->velocity.y > 0.0f, "an enemy is not chasing");
            }
            PYCO_UNUSED(tracked_distance);
            break;
        // the pause: a real P down the whole path - the application's translation, the loop's
        // gate, the dialog - and the clock standing still behind it
        case 200:
            _push_key(window, application::key_t::p, true);
            _push_key(window, application::key_t::p, false);
            break;
        case 204:
            _check(&test, game.paused && hud.pause_open, "P did not pause the game");
            paused_clock = game.clock;
            break;
        case 208:
            _check(&test, game.clock == paused_clock, "the clock ran on behind the pause dialog");
            _push_key(window, application::key_t::p, true); // and out again, from under the Resume button that holds the keyboard
            _push_key(window, application::key_t::p, false);
            break;
        case 212:
            _check(&test, !game.paused && !hud.pause_open, "P did not resume the game");
            _check(&test, game.clock > paused_clock, "the clock did not start again after the pause");
            break;
        // the second weapon and its modifiers: the upgrade tree's two edges, checked as the
        // deck rather than as a story - `needs` is what keeps a modifier for a weapon nobody
        // owns out of a level-up, and there is no other way to find out that it does
        case 220:
        {
            random_t saved = game.random; // the deck is dealt from the run's own stream: put it back
            bool offered_modifier = false;
            for (uint32_t draw = 0; draw < 200; draw++)
            {
                _offer_upgrades(&game);
                for (uint32_t index = 0; index < game.offered_count; index++)
                {
                    offered_modifier = offered_modifier || UPGRADES[game.offered[index]].needs == UPGRADE_DAGGER;
                }
            }
            _check(&test, !offered_modifier, "a dagger modifier was offered before the dagger");
            game.random = saved;
            // the weapon itself: a node under the player, and a second take is one more dagger
            _apply_upgrade(&game, UPGRADE_DAGGER);
            nodes::node_t thrower = _thrower_of(&game);
            _check(&test, nodes::valid(&game.tree, thrower) && nodes::equals(nodes::parent(&game.tree, thrower), game.player), "the thrower is not a child of the player");
            _apply_upgrade(&game, UPGRADE_DAGGER);
            _check(&test, ((const thrower_t *)nodes::data_const(&game.tree, thrower))->count == 2, "a second dagger upgrade did not add a dagger to the throw");
            _apply_upgrade(&game, UPGRADE_DAGGER_FAN);
            break;
        }
        case 222:
        {
            // a pattern is a choice, so the one not taken leaves the deck; and a thrown volley
            // is `count` daggers, each carrying the thrower's pierce
            random_t saved = game.random;
            bool offered_ring = false;
            for (uint32_t draw = 0; draw < 200; draw++)
            {
                _offer_upgrades(&game);
                for (uint32_t index = 0; index < game.offered_count; index++)
                {
                    offered_ring = offered_ring || game.offered[index] == UPGRADE_DAGGER_RING;
                }
            }
            _check(&test, !offered_ring, "both ways of throwing were offered");
            game.random = saved;
            uint32_t daggers = 0;
            nodes::view_t bullets = nodes::view(&game.tree, game.types.bullet);
            for (uint32_t row = 0; row < bullets.count; row++)
            {
                daggers += ((const bullet_t *)((const uint8_t *)bullets.data + (size_t)row * bullets.stride))->pierce > 0 ? 1 : 0;
            }
            _check(&test, daggers >= 2, "the thrower threw no volley of daggers");
            break;
        }
        case 400:
        {
            _check(&test, bullets_seen > 0, "the pistol never fired");
            _check(&test, kills_seen > 0, "nothing was killed in six seconds");
            _check(&test, gems_seen > 0, "no gem was dropped");
            _check(&test, _player(&game)->xp > 0 || _player(&game)->level > 1, "no gem was picked up");
            // the level-up dialog, opened by the threshold and answered through a real key
            player_t *player = _player(&game);
            level_before = player->level;
            player->xp = player->xp_next;
            break;
        }
        case 403:
            _check(&test, game.choosing && hud.levelup_open, "the level-up dialog did not open at the threshold");
            _push_key(window, application::key_t::enter, true);
            _push_key(window, application::key_t::enter, false);
            break;
        case 407:
            _check(&test, !game.choosing && _player(&game)->level == level_before + 1, "Enter on the first row did not take the upgrade");
            // the second weapon: attached under the player with its blade under it, and its pose on the orbit
            _add_blade(&game);
            _add_blade(&game);
            break;
        case 410:
        {
            nodes::node_t orbit = _orbit_of(&game);
            _check(&test, nodes::valid(&game.tree, orbit) && nodes::equals(nodes::parent(&game.tree, orbit), game.player), "the orbit is not a child of the player");
            _check(&test, nodes::child_count(&game.tree, orbit) == 2, "two blades were not attached under the orbit");
            nodes::node_t blade = nodes::first_child(&game.tree, orbit);
            float32_t radius = ((orbit_t *)nodes::data(&game.tree, orbit))->radius;
            _check(&test, nodes::world_matrix2(&game.tree, blade) && fabsf(_length(_world_position(&game, blade) - _body(&game, game.player)->position) - radius) < 0.5f, "a blade's world pose is not on the orbit");
            // streaming: teleport far, so the old chunks leave and new ones arrive
            chunks_before = (2 * CHUNK_RING + 1) * (2 * CHUNK_RING + 1);
            chunk_x_before = game.chunks.data[0].x;
            // a unique landmark in the chunk the player stands on, resolved later from a node of another
            nodes::node_t here = _find_chunk(&game, (int32_t)floorf(_body(&game, game.player)->position.x / CHUNK_SIZE), (int32_t)floorf(_body(&game, game.player)->position.y / CHUNK_SIZE))->node;
            nodes::set_name(&game.tree, here, "landmark");
            _check(&test, nodes::set_unique(&game.tree, here, true), "the landmark could not be made unique in the arena");
            _body(&game, game.player)->position.x += CHUNK_SIZE * 2.0f; // one ring over: the landmark stays alive
            break;
        }
        case 414:
        {
            nodes::node_t landmark = nodes::unique(&game.tree, game.player, "landmark");
            _check(&test, nodes::valid(&game.tree, landmark), "the landmark chunk did not survive a move of two chunks");
            nodes::node_t other = game.chunks.data[game.chunks.length - 1].node;
            _check(&test, nodes::valid(&game.tree, other) && nodes::equals(nodes::resolve_path(&game.tree, other, "%landmark"), landmark), "a path from one chunk to a unique node of another did not resolve through the arena's scope");
            _body(&game, game.player)->position.x += CHUNK_SIZE * 8.0f; // far: everything left behind goes
            break;
        }
        case 420:
        {
            bool all_new = true;
            for (uint32_t index = 0; index < game.chunks.length; index++)
            {
                all_new = all_new && abs(game.chunks.data[index].x - chunk_x_before) > CHUNK_RING;
            }
            // the ring is (2 * CHUNK_RING + 1) squared, and a walk keeps one more column behind it
            // for a while (a chunk leaves one ring further out than it arrives), so the count
            // is a range and not a number
            _check(&test, all_new && game.chunks.length >= chunks_before && game.chunks.length <= chunks_before + 2 * (2 * CHUNK_RING + 1), "the chunks did not stream after a long move");
            _check(&test, !nodes::valid(&game.tree, nodes::unique(&game.tree, game.player, "landmark")), "a chunk left behind is still alive");
            // the waves and the boss are due by the clock, so the clock is moved to just short of
            // the second minute: the four waves behind it arrive one a frame and the boss on the mark
            spawned_before = ((const spawner_t *)nodes::data_const(&game.tree, game.spawner))->spawned;
            game.clock = BOSS_INTERVAL - FIXED_STEP * 1.5f;
            break;
        }
        // The axe clears the swarm and leaves the boss standing: a pickup off the floor is not
        // the answer to the thing a run is asked to fight. The swarm is placed rather than
        // waited for - the clock was moved by hand a moment ago, so everything the waves
        // brought is still out at the spawn ring - and the boss is put near enough to be inside
        // the burst and far enough not to be touching the player, which would end the run
        // mid-check. It is placed on one frame and burst on the next, because the burst asks
        // the **grid**, which is built at the top of a step: an enemy created after that step
        // is in no cell of it.
        case 424:
        {
            boss_view_t bosses = _boss_on_field(&game);
            vector2_t here = _body(&game, game.player)->position;
            for (uint32_t index = 0; index < 3; index++)
            {
                _spawn_enemy(&game, 0, _on_ring(here, TAU * (float32_t)index / 3.0f, 40.0f));
            }
            if (nodes::valid(&game.tree, bosses.node))
            {
                _body(&game, bosses.node)->position = here + vector2_t{60.0f, 0.0f};
            }
            break;
        }
        case 426:
        {
            boss_view_t bosses = _boss_on_field(&game);
            vector2_t here = _body(&game, game.player)->position;
            float32_t boss_health = nodes::valid(&game.tree, bosses.node) ? ((const enemy_t *)nodes::data_const(&game.tree, bosses.node))->health : 0.0f;
            nodes::aspect_view_t view = nodes::aspect_view(&game.tree, game.types.body);
            bodies_t axe = _bodies(&game, view);
            body_t *axe_bodies = axe.rows;
            float32_t swarm = 0.0f, left = 0.0f;
            for (uint32_t row = 0; row < view.count; row++)
            {
                const enemy_t *one = _is(axe.owner_types, row, game.types.enemy) ? _enemy_at(axe, row) : nullptr;
                swarm += one && one->rank == RANK_ENEMY && _length(axe_bodies[row].position - here) < AXE_RADIUS ? one->health : 0.0f;
            }
            _collect(&game, PICKUP_AXE, here, axe);
            for (uint32_t row = 0; row < view.count; row++)
            {
                const enemy_t *one = _is(axe.owner_types, row, game.types.enemy) ? _enemy_at(axe, row) : nullptr;
                left += one && one->rank == RANK_ENEMY && _length(axe_bodies[row].position - here) < AXE_RADIUS ? maximum(one->health, 0.0f) : 0.0f;
            }
            _check(&test, swarm > 0.0f && left == 0.0f, "the axe did not clear the swarm around the player");
            _check(&test, boss_health > 0.0f && ((const enemy_t *)nodes::data_const(&game.tree, bosses.node))->health == boss_health, "the axe took health off the boss");
            break;
        }
        case 427:
        {
            const spawner_t *spawner = (const spawner_t *)nodes::data_const(&game.tree, game.spawner);
            uint32_t waves = (uint32_t)(BOSS_INTERVAL / WAVE_INTERVAL);
            uint32_t wave_total = 0;
            for (uint32_t wave = 1; wave <= waves; wave++)
            {
                wave_total += WAVE_BASE + WAVE_GROWTH * wave;
            }
            _check(&test, spawner->wave == waves, "the waves due by the second minute did not all arrive");
            _check(&test, spawner->spawned - spawned_before >= wave_total + 1, "the waves did not bring the enemies their sizes add up to");
            boss_view_t bosses = _boss_on_field(&game);
            _check(&test, spawner->boss_groups == 1 && bosses.count == 1 && nodes::valid(&game.tree, bosses.node), "no boss on the second minute");
            const enemy_t *boss = (const enemy_t *)nodes::data_const(&game.tree, bosses.node);
            _check(&test, boss && boss->rank == RANK_BOSS && boss->scale == 2.0f && boss->maximum_health == BOSS_HEALTH, "the boss is not the boss template");
            _check(&test, hud.boss_bar, "the HUD did not draw the boss's bar");
            // the boss killed: a ring of gems, its crate and a pickup beside it, the bar gone
            gems_before_boss = _count_type(&game, game.types.gem);
            pickups_before_boss = _count_type(&game, game.types.pickup);
            ((enemy_t *)nodes::data(&game.tree, bosses.node))->health = 0.0f;
            break;
        }
        case 430:
        {
            _check(&test, _boss_on_field(&game).count == 0 && !hud.boss_bar, "the boss's bar outlived the boss");
            _check(&test, _count_type(&game, game.types.gem) >= gems_before_boss + BOSS_GEMS - 1, "the boss did not drop its ring of gems");
            _check(&test, _count_type(&game, game.types.pickup) >= pickups_before_boss + 2, "the boss did not drop its crate and a pickup");
            // the clock to just short of the final boss: the groups behind it arrive one a frame -
            // one, two and two bosses - and then the final boss alone, with the game still on
            game.clock = WIN_SECONDS - FIXED_STEP * 1.5f;
            break;
        }
        case 438:
        {
            const spawner_t *spawner = (const spawner_t *)nodes::data_const(&game.tree, game.spawner);
            boss_view_t bosses = _boss_on_field(&game);
            uint32_t expected = 1;
            for (uint32_t group = 1; !_boss_group_is_final(group); group++)
            {
                expected += _boss_count(group);
            }
            _check(&test, spawner->final_spawned && !game.over, "the final boss did not arrive on the mark, or the clock ended the game");
            _check(&test, bosses.count == expected && bosses.rank == RANK_FINAL && hud.boss_bar, "the boss groups did not bring what they add up to, with the final boss over them");
            // the final boss killed: the win
            ((enemy_t *)nodes::data(&game.tree, bosses.node))->health = 0.0f;
            break;
        }
        case 441:
            _check(&test, game.over && game.won && hud.gameover_open, "killing the final boss did not win the game");
            _push_key(window, application::key_t::enter, true);
            _push_key(window, application::key_t::enter, false);
            break;
        case 445:
            _check(&test, !game.over && !game.won && _player(&game)->kills == 0 && _player(&game)->health > 0.0f && !hud.gameover_open, "Restart did not put a fresh arena up after the win");
            // the other end: health to zero opens the dialog, Restart puts a fresh arena up
            _player(&game)->health = 0.0f;
            break;
        case 449:
            _check(&test, game.over && !game.won && hud.gameover_open, "the game over dialog did not open at zero health");
            _push_key(window, application::key_t::enter, true);
            _push_key(window, application::key_t::enter, false);
            break;
        case 453:
        {
            _check(&test, !game.over && _player(&game)->kills == 0 && _player(&game)->health > 0.0f && !hud.gameover_open, "Restart did not put a fresh arena up");
            // the node panel over the live tree, opened as I opens it
            loop->inspecting = true;
            loop->inspected_clock = game.clock;
            break;
        }
        case 457:
        {
            _check(&test, loop->outline._rows.length == nodes::count(&game.tree), "the node panel's outline does not list every node of the live tree");
            _check(&test, game.clock == loop->inspected_clock, "the clock moved under the node panel");
            uint32_t diagnostics = 0;
            ui::diagnostics(panel, &diagnostics);
            _check(&test, diagnostics == 0, "the frame has ui diagnostics");
            application::request_quit();
            break;
        }
        default:
            break;
        }
        kills_seen = maximum(kills_seen, _player(&game)->kills);
        bullets_seen = maximum(bullets_seen, _count_type(&game, game.types.bullet));
        gems_seen = maximum(gems_seen, _count_type(&game, game.types.gem));
        step++;
    }

    bool take_screenshot = screenshot_path && drawn == screenshot_frame;
    if (!headless)
    {
        float64_t mark = now();
        records_t batch = _build_records(&game);
        game.cost_records += now() - mark;
        uint32_t first = batch.total ? graphics::append(gpu, records, batch.records, batch.total * (uint32_t)sizeof(survivors_shader::record_t)) : 0;
        graphics::commands_t commands = graphics::begin_frame(gpu);
        if (!handle_is_valid(commands.handle))
        {
            return;
        }
        if (graphics::begin_window(commands, window))
        {
            int32_t pixels_x = 0, pixels_y = 0;
            application::pixel_size(window, &pixels_x, &pixels_y);
            float32_t density = application::content_scale(window);
            survivors_shader::view view = {};
            view.camera = _body(&game, game.player)->position;
            view.scale = {2.0f * ZOOM * density / (float32_t)maximum(pixels_x, 1), -2.0f * ZOOM * density / (float32_t)maximum(pixels_y, 1)};
            graphics::pass_description_t pass = {};
            pass.color_targets[0].clear = color(0.24f, 0.16f, 0.12f); // nothing sand-colored: a gap in the ground shows
            pass.label = "sprites";
            graphics::begin_pass(commands, pass);
            if (batch.total && first != graphics::RECORD_NONE)
            {
                graphics::apply_pipeline(commands, pipeline);
                graphics::apply_uniforms(commands, graphics::shader_stage_t::vertex, survivors_shader::view_SLOT, &view, sizeof(view));
                for (uint32_t sheet_index = 0; sheet_index < SHEET_COUNT; sheet_index++)
                {
                    if (batch.count[sheet_index] == 0 || !graphics::is_valid(gpu, textures[sheet_index]))
                    {
                        continue;
                    }
                    graphics::bindings_t bindings = {};
                    bindings.vertex_buffers[0] = vertex_buffer;
                    bindings.index_buffer = index_buffer;
                    bindings.vertex.storage_buffers[0] = graphics::records_buffer(gpu, records);
                    bindings.fragment.textures[0] = textures[sheet_index];
                    bindings.fragment.samplers[0] = sampler;
                    graphics::apply_bindings(commands, bindings);
                    graphics::draw_indexed(commands, 0, 6, 0, batch.count[sheet_index], first + batch.first[sheet_index]);
                }
            }
            graphics::end_pass(commands);
            ui::render(panel, commands); // the interface, in the game's frame, in its own pass
            if (take_screenshot)
            {
                graphics::screenshot(gpu, screenshot_path);
            }
            graphics::end_window(commands);
        }
        graphics::end_frame(commands);
    }
    else
    {
        ui::present(panel, color(0.24f, 0.16f, 0.12f));
    }
    if (screenshot_path && drawn > screenshot_frame)
    {
        application::request_quit();
    }
    if (close_after && drawn >= close_after)
    {
        application::request_quit();
    }
}

int main(int argument_count, char **arguments)
{
    const char *screenshot_path = nullptr;
    uint64_t screenshot_frame = 8;
    uint32_t close_after = 0;
    bool selftest = false;
    bool benchmark = false;
    bool inspect = false;
    bool track_memory = false;
    bool stage_levelup = false;
    bool stage_gameover = false;
    bool stage_pause = false;
    uint32_t granted[32] = {}; // --upgrade: a build handed over at the start, for looking at a weapon
    uint32_t granted_count = 0;
    int32_t width = 1280;
    int32_t height = 720;
    uint64_t seed = 7;
    float64_t pinned_time = 0.0;
    uint32_t benchmark_enemies = 20000;
    uint32_t benchmark_frames = 600;
    for (int index = 1; index < argument_count; index++)
    {
        const char *argument = arguments[index];
        if (strcmp(argument, "--screenshot") == 0 && index + 1 < argument_count)
        {
            screenshot_path = arguments[++index];
        }
        else if (strcmp(argument, "--frames") == 0 && index + 1 < argument_count)
        {
            screenshot_frame = (uint64_t)atoi(arguments[++index]);
            benchmark_frames = (uint32_t)screenshot_frame;
        }
        else if (strcmp(argument, "--close-after") == 0 && index + 1 < argument_count)
        {
            close_after = (uint32_t)atoi(arguments[++index]);
        }
        else if (strcmp(argument, "--selftest") == 0)
        {
            selftest = true;
        }
        else if (strcmp(argument, "--benchmark") == 0)
        {
            benchmark = true;
        }
        else if (strcmp(argument, "--enemies") == 0 && index + 1 < argument_count)
        {
            benchmark_enemies = (uint32_t)atoi(arguments[++index]);
        }
        else if (strcmp(argument, "--inspect") == 0)
        {
            inspect = true;
        }
        else if (strcmp(argument, "--track-memory") == 0)
        {
            track_memory = true;
        }
        else if (strcmp(argument, "--width") == 0 && index + 1 < argument_count)
        {
            width = atoi(arguments[++index]);
        }
        else if (strcmp(argument, "--height") == 0 && index + 1 < argument_count)
        {
            height = atoi(arguments[++index]);
        }
        else if (strcmp(argument, "--seed") == 0 && index + 1 < argument_count)
        {
            seed = (uint64_t)atoll(arguments[++index]);
        }
        else if (strcmp(argument, "--time") == 0 && index + 1 < argument_count)
        {
            pinned_time = atof(arguments[++index]);
        }
        else if (strcmp(argument, "--upgrade") == 0 && index + 1 < argument_count)
        {
            // matched by name, case-insensitively, so `--upgrade dagger --upgrade fanned` is a
            // build: the only way a headless run reaches one, since it cannot answer a level-up
            const char *what = arguments[++index];
            bool found = false;
            for (uint32_t upgrade = 0; upgrade < UPGRADE_COUNT && granted_count < PYCO_COUNT_OF(granted); upgrade++)
            {
                if (_name_contains(UPGRADES[upgrade].name, what))
                {
                    granted[granted_count++] = upgrade;
                    found = true;
                    break;
                }
            }
            if (!found)
            {
                log_warn("survivors: no upgrade matching '%s'", what);
            }
        }
        else if (strcmp(argument, "--open") == 0 && index + 1 < argument_count)
        {
            const char *what = arguments[++index];
            stage_levelup = strcmp(what, "levelup") == 0;
            stage_gameover = strcmp(what, "gameover") == 0;
            stage_pause = strcmp(what, "pause") == 0;
        }
    }
    bool headless = selftest || benchmark;

    allocator_t *allocator = nullptr;
    tracking_allocator_t tracking = {};
    allocator_t tracked = {};
    if (track_memory)
    {
        tracking_init(&tracking);
        tracking_set_scope(&tracking, "survivors");
        tracked = tracking_allocator(&tracking);
        allocator = &tracked;
    }
    allocator_t *owned = allocator ? allocator : allocator_default();

    if (!application::init({.allocator = allocator}))
    {
        log_error("%s", error());
        return 1;
    }
    application::window_t window = application::make_window({.title = "pyco base - survivors", .width = width, .height = height, .hidden = headless});
    if (!application::is_valid(window))
    {
        log_error("%s", error());
        return 1;
    }

    // the device, the sprite pipeline, and the ui over it
    graphics::context_t gpu = {};
    graphics::shader_t shader = {};
    graphics::pipeline_t pipeline = {};
    graphics::buffer_t vertex_buffer = {};
    graphics::buffer_t index_buffer = {};
    graphics::records_t records = {};
    graphics::sampler_t sampler = {};
    if (!headless)
    {
        gpu = graphics::create({.debug = true, .allocator = allocator});
        if (!graphics::is_valid(gpu) || !graphics::claim(gpu, window, {}))
        {
            log_error("%s", error());
            return 1;
        }
        shader = graphics::make_shader(gpu, survivors_shader::description());
        graphics::pipeline_description_t description = {};
        description.shader = shader;
        description.vertex_buffers[0].pitch = sizeof(float32_t) * 4;
        description.vertex_attributes[0] = {0, 0, graphics::vertex_format_t::float2, 0};
        description.vertex_attributes[1] = {1, 0, graphics::vertex_format_t::float2, sizeof(float32_t) * 2};
        description.blend[0] = {true, graphics::blend_factor_t::source_alpha, graphics::blend_factor_t::one_minus_source_alpha, graphics::blend_operation_t::add,
                                graphics::blend_factor_t::one, graphics::blend_factor_t::one_minus_source_alpha, graphics::blend_operation_t::add, 0};
        description.label = "sprites";
        pipeline = graphics::make_pipeline(gpu, description);
        static const float32_t QUAD[16] = {-0.5f, -0.5f, 0.0f, 0.0f, 0.5f, -0.5f, 1.0f, 0.0f, 0.5f, 0.5f, 1.0f, 1.0f, -0.5f, 0.5f, 0.0f, 1.0f};
        static const uint16_t QUAD_INDICES[6] = {0, 1, 2, 0, 2, 3};
        vertex_buffer = graphics::make_buffer(gpu, {.usage = graphics::BUFFER_USAGE_VERTEX, .data = QUAD, .data_size = sizeof(QUAD), .label = "quad"});
        index_buffer = graphics::make_buffer(gpu, {.usage = graphics::BUFFER_USAGE_INDEX, .data = QUAD_INDICES, .data_size = sizeof(QUAD_INDICES), .label = "quad indices"});
        records = graphics::make_records(gpu, {.stride = sizeof(survivors_shader::record_t), .capacity = RECORD_CAPACITY, .label = "sprites"});
        sampler = graphics::make_sampler(gpu, {.minification_filter = graphics::filter_t::nearest, .magnification_filter = graphics::filter_t::nearest});
        if (!handle_is_valid(shader.handle) || !handle_is_valid(pipeline.handle) || !graphics::is_valid(gpu, records))
        {
            log_error("%s", error());
            return 1;
        }
    }
    ui::context_t panel = headless ? ui::create({.allocator = allocator, .window = window, .gamepad_navigation = true}) : ui::create({.allocator = allocator, .graphics = gpu, .window = window, .gamepad_navigation = true});
    if (!ui::is_valid(panel))
    {
        log_error("%s", error());
        return 1;
    }
    ui::show_inspector(panel, inspect);
    if (pinned_time > 0.0 || headless)
    {
        ui::set_motion_scale(panel, 0.0f); // a picture at a pinned clock, or a headless run, reads no clock
    }

    // the art, the sounds, the workers
    assets_t assets = {};
    _load_assets(&assets, owned);
    game_t game = {};
    game.allocator = owned;
    game.seed = seed;
    game.jobs = jobs::create({.worker_count = 4, .name = "survivors", .allocator = allocator});
    list_init(&game.chunks, owned);
    nodes::commands_init(&game.spawns, owned);
    list_init(&game.chunk_jobs, owned);
    for (uint32_t kind_index = 0; kind_index < KIND_COUNT; kind_index++)
    {
        for (uint32_t frame_index = 0; frame_index < 3; frame_index++)
        {
            game.kind_cells[kind_index][frame_index] = _cell(&assets, SHEET_ENEMIES, KINDS[kind_index].frames[frame_index]);
        }
    }
    static const char *const PLAYER_FRAMES[4] = {"player_idle", "player_walk_a", "player_walk_b", "player_dead"};
    for (uint32_t frame_index = 0; frame_index < 4; frame_index++)
    {
        game.player_cells[frame_index] = _cell(&assets, SHEET_PLAYERS, PLAYER_FRAMES[frame_index]);
    }
    game.bullet_cell = _cell(&assets, SHEET_WEAPONS, "bullet");
    game.knife_cell = _cell(&assets, SHEET_WEAPONS, "knife");
    game.gem_cell = _cell(&assets, SHEET_TILES, "coin");
    for (uint32_t kind = 0; kind < PICKUP_COUNT; kind++)
    {
        game.pickup_cells[kind] = _cell(&assets, kind == PICKUP_CRATE ? SHEET_TILES : SHEET_WEAPONS, PICKUP_SPRITES[kind]);
    }
    static const char *const GROUND[3] = {"sand", "sand_speckled", "sand_dots"};
    static const char *const DECORATIONS[6] = {"cactus", "cactus_small", "shrub", "tree", "mound", "stone"};
    game.ground_cell_count = PYCO_COUNT_OF(GROUND);
    for (uint32_t ground_index = 0; ground_index < game.ground_cell_count; ground_index++)
    {
        game.ground_cells[ground_index] = _cell(&assets, SHEET_TILES, GROUND[ground_index]);
    }
    game.decoration_cell_count = PYCO_COUNT_OF(DECORATIONS);
    for (uint32_t decoration_index = 0; decoration_index < game.decoration_cell_count; decoration_index++)
    {
        game.decoration_cells[decoration_index] = _cell(&assets, SHEET_TILES, DECORATIONS[decoration_index]);
    }
    if (!headless)
    {
        game.mixer = audio::create({.allocator = allocator});
        if (audio::is_valid(game.mixer))
        {
            char path[filesystem::MAXIMUM_PATH];
            static const char *const SOUNDS[6] = {"shoot-a", "hurt-a", "coin-a", "explosion-a", "lose-a", "select-a"};
            audio::sound_t *slots[6] = {&game.sound_shoot, &game.sound_hurt, &game.sound_coin, &game.sound_explosion, &game.sound_lose, &game.sound_select};
            for (uint32_t sound_index = 0; sound_index < 6; sound_index++)
            {
                snprintf(path, sizeof(path), "%s/desert-shooter/Sounds/%s.ogg", KENNEY_DIRECTORY, SOUNDS[sound_index]);
                *slots[sound_index] = audio::load_sound(game.mixer, path);
            }
            audio::set_master_volume(game.mixer, 0.5f);
        }
    }
    graphics::texture_t textures[SHEET_COUNT] = {};
    if (!headless && assets.ready)
    {
        for (uint32_t sheet_index = 0; sheet_index < SHEET_COUNT; sheet_index++)
        {
            const image_t &image = assets.images[sheet_index];
            textures[sheet_index] = graphics::make_texture(gpu, {.width = image.width, .height = image.height, .data = image.pixels, .data_size = image.width * image.height * 4, .label = SHEET_FILES[sheet_index]});
        }
    }

    // the two trees: the templates, and the live one
    nodes::tree_init(&game.templates, owned);
    _register_types(&game.templates, &game.template_types);
    _build_templates(&game);
    nodes::tree_init(&game.tree, owned);
    _register_types(&game.tree, &game.types);
    _reset(&game);
    for (uint32_t index = 0; index < granted_count; index++)
    {
        _apply_upgrade(&game, granted[index]); // --upgrade: the build before the first frame
    }

    // --time: the simulation run to that clock before anything is drawn, at the fixed step, under
    // a puppet that plays the way a person does - away from the enemies close to it, which is what
    // survives a wave, and a drifting circle over the gems it drops when nothing is close - so the
    // enemies of that minute are in the picture rather than the game over dialog
    for (float64_t simulated = 0.0; simulated < pinned_time; simulated += FIXED_STEP)
    {
        _step(&game, FIXED_STEP, _puppet_input(&game, (float32_t)simulated), false);
        application::poll(); // rewinds the frame arena the grid is built in
        if (game.choosing)
        {
            _apply_upgrade(&game, game.offered[0]); // the first offer, so a pinned clock is deterministic
            game.choosing = false;
        }
    }

    // --benchmark: the systems' cost at N enemies over M frames, printed and nothing drawn
    if (benchmark)
    {
        for (uint32_t enemy_index = 0; enemy_index < benchmark_enemies; enemy_index++)
        {
            float32_t angle = random_float(&game.random) * TAU;
            float32_t distance = 60.0f + random_float(&game.random) * 500.0f;
            _spawn_enemy(&game, enemy_index % KIND_COUNT, vector2_t{cosf(angle), sinf(angle)} * distance);
        }
        _add_blade(&game);
        _add_blade(&game);
        float64_t *frame_costs = allocate_array<float64_t>(owned, benchmark_frames);
        for (uint32_t frame_index = 0; frame_index < benchmark_frames; frame_index++)
        {
            float64_t start = now();
            _step(&game, FIXED_STEP, {0.3f, 0.2f}, true);
            _build_records(&game);
            frame_costs[frame_index] = now() - start;
            application::poll();
            player_t *player = _player(&game);
            player->health = player->maximum_health; // immortal, so the run is the same length every time
            if (game.choosing)
            {
                _apply_upgrade(&game, UPGRADE_DAMAGE);
                game.choosing = false;
            }
        }
        // the median, the p90 and the worst of the whole frame, then the per-system averages
        for (uint32_t first = 1; first < benchmark_frames; first++)
        {
            float64_t value = frame_costs[first];
            uint32_t at = first;
            while (at > 0 && frame_costs[at - 1] > value)
            {
                frame_costs[at] = frame_costs[at - 1];
                at--;
            }
            frame_costs[at] = value;
        }
        float64_t frames = (float64_t)benchmark_frames;
        printf("survivors benchmark: %u enemies, %u frames, %u bodies, %u sprites\n", benchmark_enemies, benchmark_frames, nodes::count(&game.tree, game.types.body), nodes::count(&game.tree, game.types.sprite));
        printf("  frame: median %.3f ms, p90 %.3f ms, worst %.3f ms\n", frame_costs[benchmark_frames / 2] * 1000.0, frame_costs[benchmark_frames * 9 / 10] * 1000.0, frame_costs[benchmark_frames - 1] * 1000.0);
        printf("  grid %.3f  chase %.3f  separation %.3f  integrate %.3f  weapons %.3f  hits %.3f  pose %.3f  ms a frame\n",
               game.cost_grid / frames * 1000.0, game.cost_chase / frames * 1000.0, game.cost_separation / frames * 1000.0, game.cost_integrate / frames * 1000.0,
               game.cost_weapons / frames * 1000.0, game.cost_hits / frames * 1000.0, game.cost_pose / frames * 1000.0);
        free(owned, frame_costs, (size_t)benchmark_frames * sizeof(float64_t));
    }

    static loop_t loop = {};
    loop.game = &game;
    loop.tracking = &tracking;
    loop.window = window;
    loop.panel = panel;
    loop.gpu = gpu;
    loop.pipeline = pipeline;
    loop.vertex_buffer = vertex_buffer;
    loop.index_buffer = index_buffer;
    loop.records = records;
    loop.sampler = sampler;
    for (uint32_t sheet_index = 0; sheet_index < SHEET_COUNT; sheet_index++)
    {
        loop.textures[sheet_index] = textures[sheet_index];
    }
    loop.headless = headless;
    loop.selftest = selftest;
    loop.track_memory = track_memory;
    loop.scripted = selftest || screenshot_path || close_after || pinned_time > 0.0;
    loop.stage_levelup = stage_levelup;
    loop.stage_gameover = stage_gameover;
    loop.stage_pause = stage_pause;
    loop.pinned_time = pinned_time;
    loop.screenshot_path = screenshot_path;
    loop.screenshot_frame = screenshot_frame;
    loop.close_after = close_after;
    loop.outline.tree.allocator = game.allocator;
    loop.properties.allocator = game.allocator;
    selftest_t &test = loop.test;
    int32_t result = 0;
    if (!benchmark)
    {
        // In play the game runs at the library's own rate at every level - the display's in front,
        // thirty behind another window, which it never is for long: going there pauses it.
        application::run(_frame, &loop);
    }

    if (selftest)
    {
        printf("survivors selftest: %u check(s), %u failure(s)\n", test.checks, test.failures);
        result = test.failures ? 1 : 0;
    }

    // everything back: the live tree first, since its release hooks are none and its columns own nothing
    for (uint32_t index = 0; index < game.chunk_jobs.length; index++)
    {
        nodes::tree_free(&game.chunk_jobs.data[index]->tree);
        free(owned, game.chunk_jobs.data[index], sizeof(chunk_job_t));
    }
    list_free(&game.chunk_jobs);
    list_free(&game.chunks);
    ui::clear_nodes_outline(&loop.outline);
    ui::clear_properties(&loop.properties);
    nodes::commands_free(&game.spawns);
    nodes::tree_free(&game.tree);
    nodes::tree_free(&game.templates);
    jobs::destroy(game.jobs);
    ui::destroy(panel);
    if (audio::is_valid(game.mixer))
    {
        audio::destroy(game.mixer);
    }
    _free_assets(&assets);
    if (graphics::is_valid(gpu))
    {
        for (uint32_t sheet_index = 0; sheet_index < SHEET_COUNT; sheet_index++)
        {
            if (graphics::is_valid(gpu, textures[sheet_index]))
            {
                graphics::destroy(gpu, textures[sheet_index]);
            }
        }
        graphics::destroy(gpu, sampler);
        graphics::destroy(gpu, records);
        graphics::destroy(gpu, pipeline);
        graphics::destroy(gpu, shader);
        graphics::destroy(gpu, index_buffer);
        graphics::destroy(gpu, vertex_buffer);
        graphics::destroy(gpu);
    }
    application::destroy(window);
    application::shutdown();
    if (track_memory)
    {
        tracking_stats_t stats = tracking_stats(&tracking);
        log_info("survivors: %llu live block(s), %llu byte(s); peak %llu", (unsigned long long)stats.live_count, (unsigned long long)stats.live_bytes, (unsigned long long)stats.peak_bytes);
        result = (!tracking_check(&tracking) || stats.live_count != 0) ? 1 : result;
        tracking_free(&tracking);
    }
    return result;
}
