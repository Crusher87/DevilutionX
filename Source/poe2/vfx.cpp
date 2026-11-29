/**
 * @file poe2/vfx.cpp
 *
 * POE2 Mashup effects engine. The effects live in the world's isometric pixel space (a tile's centre is at
 * ((x - y) * 32, (x + y) * 16)), move on with real time, and are drawn as triangles: glowing ones added together into
 * their own layer (which is blurred for bloom), dark ones (smoke, dust, scorch marks) blended straight onto the world.
 *
 * The physics debris (chips of stone, sparks, drops of blood) is the one part that moves over the floor in tile units, so
 * it can bounce off the dungeon's walls: it reads the map's solid tiles and nothing else of the game.
 */
#include "poe2/vfx.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <magic_enum/magic_enum.hpp>

#include "dead.h"
#include "diablo.h"
#include "engine/dx.h"
#include "engine/palette.h"
#include "engine/render/clx_render.hpp"
#include "engine/render/dun_render.hpp"
#include "engine/render/scrollrt.h"
#include "engine/size.hpp"
#include "engine/surface.hpp"
#include "headless_mode.hpp"
#include "items.h"
#include "levels/dun_tile.hpp"
#include "levels/dun_tile_data.hpp"
#include "levels/gendung.h"
#include "levels/tile_properties.hpp"
#include "lighting.h"
#include "missiles.h"
#include "monster.h"
#include "objects.h"
#include "options.h"
#include "player.h"
#include "poe2/atmosphere.hpp"
#include "poe2/bound_demons.hpp"
#include "poe2/camera_shake.hpp"
#include "poe2/crows.hpp"
#include "poe2/defenses.hpp"
#include "poe2/floor_chests.hpp"
#include "poe2/hd_light.hpp"
#include "poe2/loot_filter.hpp"
#include "poe2/moments.hpp"
#include "poe2/monster_armour.hpp"
#include "poe2/monster_mods.hpp"
#include "poe2/props.hpp"
#include "poe2/skill_lab.hpp"
#include "poe2/skill_looks.hpp"
#include "poe2/telemetry.hpp"
#include "poe2/weather.hpp"
#include "quests.h"
#include "towners.h"
#include "utils/is_of.hpp"
#include "utils/sdl_wrap.h"
#include "utils/str_cat.hpp"

#ifndef USE_SDL1
#include "utils/display.h"
#endif

namespace devilution::vfx {

namespace {

constexpr float Pi = 3.14159265F;
/** @brief A world circle of one tile's radius, in isometric pixels across. */
constexpr float TileRadius = 45.F;

struct Vec {
	float x = 0;
	float y = 0;
};

Vec operator+(Vec a, Vec b) { return { a.x + b.x, a.y + b.y }; }
Vec operator-(Vec a, Vec b) { return { a.x - b.x, a.y - b.y }; }
Vec operator*(Vec a, float s) { return { a.x * s, a.y * s }; }

float Length(Vec v) { return std::sqrt(v.x * v.x + v.y * v.y); }

struct Rgb {
	uint8_t r, g, b;
};

[[maybe_unused]] Rgb Mix(Rgb a, Rgb b, float t)
{
	t = std::clamp(t, 0.F, 1.F);
	return { static_cast<uint8_t>(a.r + (b.r - a.r) * t), static_cast<uint8_t>(a.g + (b.g - a.g) * t), static_cast<uint8_t>(a.b + (b.b - a.b) * t) };
}

/** @brief An element's colours, hottest first. */
struct Colours {
	Rgb core, mid, edge;
};

Colours ColoursOf(Element element)
{
	switch (element) {
	case Element::Fire: return { { 255, 240, 200 }, { 255, 150, 40 }, { 180, 50, 10 } };
	case Element::Cold: return { { 240, 250, 255 }, { 140, 210, 255 }, { 60, 120, 200 } };
	case Element::Lightning: return { { 255, 255, 255 }, { 170, 200, 255 }, { 110, 90, 255 } };
	case Element::Physical: return { { 255, 240, 220 }, { 200, 170, 130 }, { 110, 90, 70 } };
	case Element::Chaos: return { { 200, 255, 160 }, { 120, 220, 60 }, { 90, 30, 130 } };
	case Element::Holy: return { { 255, 250, 225 }, { 255, 210, 120 }, { 200, 140, 40 } };
	case Element::Arcane: return { { 220, 220, 255 }, { 120, 140, 255 }, { 70, 50, 180 } };
	case Element::Blood: return { { 255, 190, 180 }, { 220, 30, 30 }, { 90, 0, 0 } };
	case Element::Bone: return { { 255, 252, 240 }, { 228, 216, 190 }, { 140, 124, 100 } };
	case Element::Poison: return { { 232, 255, 150 }, { 150, 210, 40 }, { 58, 98, 18 } };
	}
	return { { 255, 255, 255 }, { 200, 200, 200 }, { 100, 100, 100 } };
}

/** @brief Arcing Sparks' violet, so its sparks never pass for Charged Bolt's blue-white bolts. */
Colours ArcingSparkColours()
{
	return { { 250, 240, 255 }, { 205, 150, 255 }, { 150, 60, 235 } };
}

/** @brief Effects' own dice: cosmetic, so they never touch the game's seeded RNG. */
uint32_t Seed = 0x9E3779B9U;

uint32_t NextRandom()
{
	Seed ^= Seed << 13;
	Seed ^= Seed >> 17;
	Seed ^= Seed << 5;
	return Seed;
}

float Random(float lo, float hi)
{
	return lo + (hi - lo) * static_cast<float>(NextRandom() & 0xFFFFFF) / static_cast<float>(0xFFFFFF);
}

[[maybe_unused]] float SeededRandom(uint32_t &seed)
{
	seed ^= seed << 13;
	seed ^= seed >> 17;
	seed ^= seed << 5;
	return static_cast<float>(seed & 0xFFFFFF) / static_cast<float>(0xFFFFFF);
}

Vec TileCentre(Point tile)
{
	return { static_cast<float>((tile.x - tile.y) * 32), static_cast<float>((tile.x + tile.y) * 16) };
}

/** @brief A point on a ground circle around centre. */
Vec OnGround(Vec centre, float radius, float angle)
{
	return centre + Vec { std::cos(angle) * radius, std::sin(angle) * radius * 0.5F };
}

enum class Shape : uint8_t {
	/** @brief A soft round glow. */
	Dot,
	/** @brief A short line along its movement, like a spark. */
	Streak,
	/** @brief A sharp splinter pointing along its movement. */
	Shard,
	/** @brief A dark lump of rock or dirt (blended, not glowing). */
	Chunk,
	/** @brief A soft puff of smoke, dust or mist (blended). */
	Puff,
};

struct Particle {
	Vec pos;
	Vec vel;
	/** @brief Height above the ground, drawn as moving up the screen. */
	float z = 0;
	float vz = 0;
	float gravity = 0;
	float drag = 0;
	float age = 0;
	float life = 1;
	float size0 = 2;
	float size1 = 0;
	Rgb c0, c1;
	float alpha = 1;
	Shape shape = Shape::Dot;
	bool bounced = false;
	/** @brief The object whose flame threw it, or -1; it goes under a hero or monster standing in front of the object. */
	int16_t flame = -1;
};

/** @brief An expanding ring on the ground (shockwaves, novas) or a glowing disc (flashes, light pools). */
struct Ring {
	Vec pos;
	float r0, r1;
	float age = 0;
	float life;
	float width;
	Rgb colour;
	float alpha;
	/** @brief 0 for a ring; a disc fills it. */
	bool disc = false;
	/** @brief Lying flat on the ground rather than facing the camera. */
	bool ground = true;
	/** @brief Blended (dust, scorch) instead of glowing. */
	bool dark = false;
	float jitter = 0;
	uint32_t seed = 1;
	/** @brief Grows fast then slows (true), or evenly. */
	bool easeOut = true;
	/** @brief Fades as it spreads, gone by its full size, instead of only near the end of its life. */
	bool fadeOut = false;
	/** @brief The object whose flame gives this glow, or -1, as for a particle. */
	int16_t flame = -1;
	/**
	 * @brief Idea 66: a wide, faint glow in the air round a flame, the way a bright light spreads in the eye. Soft already,
	 * so it goes straight on over everything, with none of the bloom's passes.
	 */
	bool haze = false;
};

struct Bolt {
	Vec from, to;
	float age = 0;
	float life;
	float width;
	Colours colours;
	uint32_t seed;
	float reseedTimer = 0;
};

struct SigilFx {
	Vec pos;
	float radius;
	float age = 0;
	float life;
	Colours colours;
	uint32_t seed;
	int glyphs;
	int star;
	/** @brief Lights and darkens the floor inside the circle; off where the hero stands in the middle of it. */
	bool floor = true;
};

/** @brief How a sweep's smear moves: level across the front, down from overhead, or round and round. */
enum class SweepKind : uint8_t {
	Flat,
	Chop,
	Spin,
};

struct Sweep {
	Vec pos;
	float facing;
	float span;
	float radius;
	/** @brief Negative while it waits to start. */
	float age = 0;
	float life;
	Colours colours;
	Element element;
	bool heavy;
	SweepKind kind = SweepKind::Flat;
	/**
	 * @brief A flat sweep going the other way, from the hero's left to his right: a backhand. Otherwise it goes from his
	 * right to his left, as every hero swings right-handed.
	 */
	bool reverse = false;
	/** @brief How far a flat sweep rises at the hero's right and falls at his left, in pixels: a diagonal cut. */
	float tilt = 0;
	/** @brief How many times a spin goes round. */
	float turns = 0;
	/** @brief The smear's thickness, as a share of its radius; 0 for the weapon's own. */
	float thickness = 0;
	float alpha = 1;
	/** @brief A staff's smear: wood rather than steel, duller and warmer, with no glint on its edge. */
	bool blunt = false;
	/** @brief The weapon's added element, shown only as a dim sheen and faint flickers along its edge. */
	Element imbued = Element::Physical;
	uint32_t seed = 1;
};

struct Crack {
	Vec pos;
	std::vector<std::array<Vec, 2>> segments;
	float age = 0;
	float life;
	Rgb glow;
};

/** @brief One crystal of an ice spike cluster, relative to the cluster's centre on the ground. */
struct Crystal {
	Vec base;
	/** @brief How far the tip leans sideways for each pixel of height. */
	Vec lean;
	float height;
	float width;
	/** @brief How long after the eruption this crystal pushes up, in ms. */
	float delay;
	/** @brief How far its tip curls aside, growing with the square of the height: a bone spike's or a rib's curve. */
	Vec curl {};
};

/** @brief A branch of frost growing over the ground from an ice spike, offsets from its foot; starts once growth reaches from. */
struct FrostLine {
	std::vector<Vec> points;
	float from;
};

/** @brief A big piece of a shattered ice crystal, tumbling and falling: a tapered slab wb wide at its foot and wt at its top. */
struct IceChunk {
	Vec pos;
	Vec vel;
	float z;
	float vz;
	float angle;
	float spin;
	float wb;
	float wt;
	float height;
	float life;
	float age = 0;
	bool landed = false;
};

/** @brief What bursts out of the ground: ice crystals, a cluster of bone spikes, or a cage of ribs (Bone Prison). */
enum class SpikeKind : uint8_t {
	Ice,
	Bone,
	Cage,
	/** @brief Thorny vines curling up out of the earth (Thornvine Arrow). */
	Thorn,
	/** @brief A swollen seed pod on the ground (Bloated Pods). */
	Pod,
	/** @brief A gnarled stake with a skull and glowing eyes (Plague Effigy). */
	Effigy,
	/** @brief A squat iron gas canister (Venom Sentry). */
	Canister,
	/** @brief A jagged slab of rock thrust up out of the floor (Shield Wall). */
	Earth,
	/** @brief A great golden bell of light standing on the floor (Wave of Light's bell). */
	Bell,
};

/** @brief The colours of what bursts out of the ground other than ice: its shadowed side, its face, its lit side, the earth at its foot. */
struct SpikePalette {
	Rgb shade, face, lit, dirt;
	/** @brief The chips thrown up and the dust it sheds. */
	Rgb chip, chipFade, dust, dustFade;
	/** @brief The torn ground round it and the cracks in it. */
	Rgb ground, crack;
};

SpikePalette PaletteOf(SpikeKind kind)
{
	switch (kind) {
	case SpikeKind::Thorn:
		return { { 30, 46, 18 }, { 70, 98, 36 }, { 140, 172, 74 }, { 44, 38, 22 }, { 110, 142, 56 }, { 52, 72, 28 }, { 104, 124, 66 }, { 58, 70, 38 }, { 34, 40, 20 }, { 24, 32, 14 } };
	case SpikeKind::Pod:
		return { { 64, 92, 18 }, { 140, 182, 48 }, { 214, 240, 120 }, { 48, 54, 20 }, { 172, 214, 70 }, { 80, 120, 24 }, { 130, 170, 50 }, { 70, 96, 30 }, { 40, 52, 14 }, { 30, 40, 12 } };
	case SpikeKind::Effigy:
		return { { 36, 26, 18 }, { 84, 62, 42 }, { 134, 106, 74 }, { 40, 32, 22 }, { 96, 74, 50 }, { 50, 38, 26 }, { 96, 90, 60 }, { 56, 52, 34 }, { 38, 34, 22 }, { 28, 26, 16 } };
	case SpikeKind::Bell:
		return { { 120, 86, 24 }, { 214, 170, 64 }, { 255, 238, 160 }, { 70, 58, 30 }, { 255, 226, 130 }, { 190, 150, 60 }, { 255, 240, 190 }, { 200, 170, 90 }, { 60, 50, 30 }, { 40, 34, 20 } };
	case SpikeKind::Earth:
		return { { 46, 40, 34 }, { 104, 92, 78 }, { 160, 148, 128 }, { 52, 44, 34 }, { 128, 116, 98 }, { 70, 62, 52 }, { 130, 120, 102 }, { 80, 72, 60 }, { 44, 38, 30 }, { 30, 26, 20 } };
	case SpikeKind::Canister:
		return { { 34, 36, 38 }, { 80, 84, 86 }, { 150, 156, 158 }, { 40, 40, 34 }, { 120, 126, 128 }, { 60, 62, 64 }, { 120, 160, 60 }, { 60, 84, 30 }, { 40, 44, 30 }, { 30, 32, 24 } };
	default:
		return { { 112, 96, 74 }, { 204, 191, 162 }, { 242, 235, 216 }, { 70, 58, 44 }, { 238, 230, 208 }, { 168, 152, 126 }, { 150, 138, 118 }, { 95, 86, 72 }, { 52, 42, 32 }, { 34, 27, 20 } };
	}
}

/** @brief Ice spikes bursting out of the ground: frost cracks while it waits, then the crystals, then the shatter. */
struct IceSpikeFx {
	SpikeKind kind = SpikeKind::Ice;
	/** @brief EndKeyed's key, or 0. */
	uint32_t key = 0;
	/** @brief How long the spikes stand before they break, in ms. */
	float stand;
	Vec pos;
	float age = 0;
	float life;
	float wait;
	float size;
	std::vector<Crystal> crystals;
	std::vector<FrostLine> frost;
	std::vector<IceChunk> chunks;
	bool erupted = false;
	bool shattered = false;
};

/** @brief How long the crystals stand before they shatter, and how long the shatter takes, in ms. */
constexpr float IceSpikeStand = 650;
constexpr float IceSpikeShatter = 140;
/** @brief How long a crystal takes to punch up to full height, and how long the frost marks outlast the shatter, in ms. */
constexpr float IceSpikeRise = 55;
constexpr float IceSpikeFrost = 1100;

/** @brief How a projectile's trail looks beyond its element, so each monster's spell reads differently. */
enum class TrailStyle : uint8_t {
	Plain,
	/** @brief Two wisps spiralling around its path (Succubi's blood stars). */
	Ribbon,
	/** @brief Drops falling off it (acid spit). */
	Drip,
	/** @brief Heavy molten blobs: drips, embers and smoke (magma balls). */
	Magma,
	/** @brief A throbbing orb shedding motes (the Hellfire liches' and orbs' flares). */
	Orb,
};

struct Trail {
	std::array<Vec, 10> points;
	int count = 0;
	Element element = Element::Fire;
	uint32_t frame = 0;
	float emit = 0;
	/** @brief An arrow or bolt: a pale streak behind it and sparks where it stops. */
	bool arrow = false;
	TrailStyle style = TrailStyle::Plain;
	/** @brief Monsters' spells are a little smaller than the hero's, bosses' bigger. */
	float scale = 1;
	/** @brief The skill that fired it, whose look its trail takes (poe2/skill_looks.hpp). */
	uint8_t skillKind = 0;
	uint8_t skillId = 0;
};

constexpr size_t MaxParticles = 4000;

std::vector<Particle> Particles;
std::vector<Ring> Rings;
std::vector<Bolt> Bolts;
std::vector<SigilFx> Sigils;

/** @brief A pillar of light standing up from the ground. */
struct Beam {
	Vec pos;
	float age = 0;
	float life;
	float height;
	float width;
	Colours colours;
};

std::vector<Beam> Beams;

/** @brief A loot filter beam: a steady column of light over a good item on the ground, this frame. */
struct LootBeamFx {
	Vec pos;
	Rgb colour;
	float alpha;
	/** @brief Its own shimmer, so no two beams pulse together. */
	float phase;
};

std::vector<LootBeamFx> LootBeams;
/** @brief When each ground item on the level was first in sight, for the beams that show only for a while (by item seed). */
std::unordered_map<uint32_t, float> LootSeenAt;

constexpr int RitualRunes = 15;
// The level-up circle's timeline, in ms from the start.
constexpr float RitualRingMs = 450;
constexpr float RitualStarStart = 300;
constexpr float RitualStrokeMs = 170;
constexpr float RitualInnerStart = RitualStarStart + 5 * RitualStrokeMs;
constexpr float RitualInnerMs = 160;
constexpr float RitualRuneStart = 550;
constexpr float RitualRuneMs = 90;
constexpr float RitualBurnStart = 3300;
constexpr float RitualBurnMs = 900;
constexpr float RitualScorchMs = 2200;

/**
 * @brief The level-up circle: a ring of thorns that draws itself in from the front, a pentagram drawn one line at a time,
 * Diablo II runes written one by one into the band between the rings, then a burning edge that eats it from the front
 * round to the back and leaves it scorched into the floor.
 */
struct RitualFx {
	Vec pos;
	float radius;
	float age = 0;
	float life;
	Colours colours;
	uint32_t seed;
	std::array<uint8_t, RitualRunes> runes;
};

std::vector<RitualFx> Rituals;

/** @brief The 33 runes of Diablo II, El to Zod. */
constexpr size_t RuneCount = 33;
std::vector<Crack> Cracks;
std::vector<IceSpikeFx> IceSpikes;
std::vector<Sweep> Sweeps;

/** @brief Poison lying on the ground: an acid pool, a gas cloud or a bog, bubbling and steaming for its life. */
struct MiasmaFx {
	Vec pos;
	float radius;
	float age = 0;
	float life;
	MiasmaKind kind;
	uint32_t key = 0;
	uint32_t seed;
	float bubbles = 0;
	float wisps = 0;
};
std::vector<MiasmaFx> Miasmas;
/** @brief How long poison on the ground takes to spread and to fade, in ms. */
constexpr float MiasmaGrowMs = 350;
constexpr float MiasmaFadeMs = 600;

/** @brief Something thrown in an arc: a flask, a seed pod or a canister tumbling through the air. */
struct LobFx {
	Vec from;
	Vec to;
	float age = 0;
	float life;
	float height;
	float spin;
	LobKind kind;
	float drips = 0;
};
std::vector<LobFx> Lobs;

/** @brief One spike of a thorns burst: its direction on the screen, its length and width, and how soon it stabs out. */
struct ThornSpike {
	Vec dir;
	float length;
	float width;
	float delay;
};

/**
 * @brief Thorns striking back at a monster: dark red spikes stabbing out of its body all round and drawing back in, as
 * POE2 shows thorns on the enemy they hurt.
 */
struct ThornsFx {
	/** @brief The middle of the monster's body, where the spikes come out of. */
	Vec body;
	float age = 0;
	float life;
	float scale;
	std::vector<ThornSpike> spikes;
};
std::vector<ThornsFx> ThornBursts;
/** @brief How long a thorns burst lasts, in ms: the stab, a moment held, then drawn back in. */
constexpr float ThornsLifeMs = 340;
/** @brief At most this many bursts at once, however many monsters are hit. */
constexpr size_t MaxThornBursts = 10;
/** @brief When each monster may show a burst again (AmbientTime), so one shows it at most every ThornsCueGapMs. */
std::array<float, MaxMonsters> ThornsReadyAt {};
/** @brief Glows that last one frame (projectile heads). */
std::vector<Ring> FrameGlows;
/** @brief A projectile's body this frame, drawn instead of its classic sprite: a bright head and a tapering tail. */
struct Comet {
	Vec head;
	/** @brief Unit vector of its flight. */
	Vec dir;
	Element element;
	float scale;
	bool small;
	uint32_t seed;
	/** @brief A charged bolt: drawn as a crackling bolt of electricity along its path instead of a head and a tail. */
	bool bolt = false;
	/** @brief An Arcing Sparks spark: the same missile as Charged Bolt, drawn as a small quick spark instead. */
	bool sparks = false;
	/** @brief Its colours, tinted by its skill's look. */
	Colours colours {};
	/** @brief Its skill look's brightness and speed. */
	float brightness = 1;
	float speed = 1;
	/** @brief Not moving: a bolt standing where it landed or burst. */
	bool still = false;
	/** @brief How high its head is above the floor. */
	float lift = 16;
	/** @brief Where its head has been, newest first (the trail's points). */
	std::array<Vec, 10> path {};
	int pathCount = 0;
};
std::vector<Comet> FrameComets;
/** @brief The scan the effects were last drawn after; until they are, classic sprites stay. */
uint32_t LastDrawnScan = 0;
std::unordered_map<const Missile *, Trail> Trails;
/** @brief Bursts seen this frame (frame number) and whether their effect has gone off. */
struct SeenBurst {
	uint32_t frame;
	bool fired;
};
std::unordered_map<const Missile *, SeenBurst> SeenBursts;
uint32_t ScanFrame = 0;

/** @brief What a patch of the dungeon gives off while it's on screen. */
enum class Ambient : uint8_t {
	/** @brief A torch, candle or fire's flame: embers and a wisp of smoke. */
	Flame,
	/** @brief Molten rock: embers, bubbles popping and smoke. */
	Lava,
	/** @brief A pool: glints and ripples. */
	Water,
	/** @brief The Poisoned Water Supply's foul pool: duller glints and ripples in its own sickly yellow-green. */
	FoulWater,
	/** @brief A charging monster's feet: dust and speed streaks. */
	Charge,
	/** @brief A burning monster: flames licking up its body. */
	Ignite,
	/** @brief A shocked monster: sparks crackling over it. */
	Shock,
	/** @brief A chilled monster: frost drifting down off it. */
	Chill,
	/** @brief Motes of the emitter's colour rising off a monster (rarity, regeneration, extra life). */
	Motes,
	/** @brief Sparks flying off a hard-hitting monster. */
	Embers,
	/** @brief POE2 Mashup: a burning stake's big fire: a column of slow embers and soft smoke (Curtis 2026-10-29). */
	Bonfire,
	/** @brief POE2 Mashup: a small flame on the burning cross's wood, licking up off it (Curtis, Rogue run 2). */
	CrossFlame,
};

/** @brief A flame or a patch of lava or water on screen, found anew each frame. */
struct Emitter {
	Vec pos;
	/** @brief Flames: the square root of the flame's pixels. Lava and water: the share of the patch that is fluid. */
	float size;
	Ambient kind;
	Rgb colour;
	/** @brief Lava and water: half the patch's width, in world pixels. */
	float spread = 0;
	/** @brief An object's flame: the object, or -1. */
	int16_t object = -1;
	/** @brief A bonfire: how tall its flames stand, in world pixels. */
	float height = 0;
};

std::vector<Emitter> Emitters;
/**
 * @brief The flame objects a hero or monster was drawn in front of this frame, by object number: their flames go under
 * those sprites (Curtis 2026-10-23: a brazier's fire was drawn over the hero standing in front of it).
 */
std::array<bool, MAXOBJECTS> FlameBehind {};
/** @brief Real time the ambient effects have run, for their flicker and pulse. */
float AmbientTime = 0;

/** @brief A flame in an object's sprite, from the sprite's bottom left corner. */
struct HotSpot {
	Vec offset;
	float size;
};

/** @brief The flames found in each sprite frame, by its pixel data; sprites are reloaded with each level. */
std::unordered_map<const uint8_t *, std::vector<HotSpot>> HotSpots;
/** @brief The flames of a whole animation, where they sit across its frames, by the first frame's pixel data. */
std::unordered_map<const uint8_t *, std::vector<HotSpot>> SteadySpots;

/** @brief How much a monster stands out: magic and rare monsters, uniques, and the quest bosses and Diablo. */
enum class Rank : uint8_t {
	Normal,
	Magic,
	Rare,
	Unique,
	Boss,
};

/** @brief The mark under a monster of rank: a faint glow for magic and rares, a rune circle for uniques. */
struct Halo {
	Vec pos;
	float radius;
	Rank rank;
	/** @brief Resistant rares shimmer through the colours. */
	bool prismatic;
	uint32_t seed;
};

std::vector<Halo> Halos;

/** @brief The marker over a towner's head who has a quest to give (News) or is waiting on the hero (Reward). */
struct QuestMark {
	Vec pos;
	bool reward;
	float phase;
	/** @brief How long it has been showing, so it can draw itself in when it first comes into view. */
	float age;
};

std::vector<QuestMark> QuestMarks;
/** @brief When each towner's marker came into view, by towner type. */
std::unordered_map<int, float> QuestMarkSince;
/** @brief Each monster's mode last frame, to catch it starting to cast, fade, charge or die. */
std::unordered_map<const Monster *, MonsterMode> LastModes;
/** @brief Each monster's burning, shocked, frozen and chilled looks last frame, for the play log. */
std::unordered_map<const Monster *, uint8_t> LastStatus;

// The town portal's timeline, in ms from its casting.
constexpr float PortalSealMs = 480;
constexpr float PortalTearStart = 560;
constexpr float PortalOpenMs = 1050;
constexpr float PortalRaysMs = 700;
constexpr float PortalCloseMs = 360;
constexpr float PortalArriveMs = 800;
/** @brief Ms between the portal's heartbeats: now and then, not a steady pulse (Curtis 2026-10-21). */
constexpr float PortalBeatMs = 6500;
/** @brief The portal's oval: how far its centre stands above the tile, and its half width and height. */
/** Sized close to the classic portal beside it (Curtis 2026-10-21: it was a little big). */
constexpr float PortalLift = 52;
constexpr float PortalRx = 28;
constexpr float PortalRy = 52;
/** @brief The seal on the floor: its radius, and the runes written round it. */
constexpr float PortalSealRadius = TileRadius * 1.8F;
constexpr int PortalRunes = 12;

// Lazarus's red portal: a hellgate of its own, larger, heavier and slower than the town portal (Curtis 2026-10-31).
constexpr float RedPortalSealMs = 1150;
constexpr float RedPortalTearStart = 1250;
constexpr float RedPortalOpenMs = 1950;
constexpr float RedPortalCloseMs = 600;
/** @brief Ms between the red portal's slow throbs; a ripple runs out over the floor with every other one. */
constexpr float RedPortalPulseMs = 2800;
constexpr float RedPortalLift = 64;
constexpr float RedPortalRx = 35;
constexpr float RedPortalRy = 65;
constexpr float RedPortalSealRadius = TileRadius * 2.05F;
/** @brief How long a tongue of flame licking up off the red portal's rim lasts. */
constexpr float RedPortalLickMs = 700;
/** @brief Hellfire's white-hot heart, its ember orange and the black of what it has burnt. */
constexpr Rgb HellFlame { 255, 224, 150 };
constexpr Rgb HellEmber { 255, 104, 22 };
constexpr Rgb HellChar { 7, 2, 2 };

/**
 * @brief A town portal (or Lazarus's red portal), drawn by code in place of its classic swirl: a seal that writes
 * itself into the floor, a seam of light the portal tears open from, then a turning vortex that stands on the tile,
 * throws light on the floor and breathes embers, until it collapses when its missile goes.
 */
struct PortalFx {
	Vec pos;
	/** @brief The scan it was last seen in; a portal not seen this scan has closed. */
	uint32_t frame = 0;
	/** @brief Ms since it was first seen; a portal that was already open starts part way through. */
	float age = 0;
	bool red = false;
	/** @brief Whether its opening flash has gone off. */
	bool torn = false;
	/** @brief 0 to 1: a hero is stepping into it, so it pulls harder and brighter. */
	float pull = 0;
	float pullTarget = 0;
	/** @brief Ms since its missile went, once it has: it folds shut. Negative while open. */
	float closing = -1;
	/** @brief Ms since a hero stepped out of it, for the burst of light they arrive in; negative otherwise. */
	float arrived = -1;
	/** @brief Ms to its next heartbeat: a ripple over the floor and a flare over its rim. */
	float beat = PortalBeatMs;
	uint32_t seed = 1;
	std::array<uint8_t, PortalRunes> runes {};
	/** @brief The seal under it: 0 the Horadric symbol, 1 the Horadrim circle. */
	uint8_t style = 0;
	Point tile;
	/** @brief The red portal: ms since a tongue of flame licked up off its rim (negative while none), where, and ms to the next. */
	float lick = -1;
	float lickAngle = 0;
	float nextLick = 1500;
	/** @brief The red portal: the cracks its heat breaks in the floor round the seal, offsets from its tile's centre. */
	std::vector<std::array<Vec, 2>> cracks;
};

/** @brief A portal's size and timeline: the town portal's, or the red portal's larger and slower one. */
struct PortalMetrics {
	float lift;
	float rx;
	float ry;
	float seal;
	float sealMs;
	float tearStart;
	float openMs;
	float closeMs;
};

PortalMetrics MetricsOf(const PortalFx &portal)
{
	if (portal.red)
		return { RedPortalLift, RedPortalRx, RedPortalRy, RedPortalSealRadius, RedPortalSealMs, RedPortalTearStart, RedPortalOpenMs, RedPortalCloseMs };
	return { PortalLift, PortalRx, PortalRy, PortalSealRadius, PortalSealMs, PortalTearStart, PortalOpenMs, PortalCloseMs };
}

std::unordered_map<const Missile *, PortalFx> Portals;
/** @brief Portals whose missile has gone, folding shut. */
std::vector<PortalFx> ClosingPortals;

Vec CameraOrigin;
float CameraScale = 1;
int LevelKey = -1;

float Intensity()
{
	return static_cast<float>(*GetOptions().Graphics.effectIntensity) / 100.F;
}

/** @brief Turns a colour towards a skill look's colour, keeping how bright it is. */
Rgb Tinted(Rgb colour, const SkillLook &look)
{
	if (look.tint <= 0)
		return colour;
	const float light = static_cast<float>(std::max({ colour.r, colour.g, colour.b })) / 255.F;
	const Rgb target { static_cast<uint8_t>(look.r * light), static_cast<uint8_t>(look.g * light), static_cast<uint8_t>(look.b * light) };
	return Mix(colour, target, look.tint);
}

Colours Tinted(const Colours &colours, const SkillLook &look)
{
	return { Tinted(colours.core, look), Tinted(colours.mid, look), Tinted(colours.edge, look) };
}

/** @brief How much longer than made a skill look's effects last: length, and shorter when played faster. */
float Lifetime(const SkillLook &look)
{
	return look.length / look.speed;
}

int Scaled(float count)
{
	const SkillLook *look = CurrentSkillLook();
	return std::max(0, static_cast<int>(count * Intensity() * (look != nullptr ? look->amount : 1.F) + 0.5F));
}

void AddParticle(const Particle &particle)
{
	if (Particles.size() >= MaxParticles)
		return;
	const SkillLook *look = CurrentSkillLook();
	if (look == nullptr) {
		Particles.push_back(particle);
		return;
	}
	// The skill's look: bigger flies further, faster plays the whole flight quicker.
	Particle p = particle;
	const float reach = look->size * look->speed;
	p.vel = p.vel * reach;
	p.vz *= reach;
	p.gravity *= reach * look->speed;
	p.drag *= look->speed;
	p.size0 *= look->size;
	p.size1 *= look->size;
	p.life *= Lifetime(*look);
	p.alpha *= look->brightness;
	// Rock and dust keep their colour.
	if (IsNoneOf(p.shape, Shape::Chunk, Shape::Puff)) {
		p.c0 = Tinted(p.c0, *look);
		p.c1 = Tinted(p.c1, *look);
	}
	Particles.push_back(p);
}

/** @brief A spray of particles outward on the ground plane. */
void Spray(Vec pos, int count, float speedLo, float speedHi, float lifeLo, float lifeHi, Shape shape, Rgb c0, Rgb c1, float size0, float size1, float vzLo, float vzHi, float gravity, float drag, float alpha)
{
	for (int i = 0; i < count; i++) {
		const float angle = Random(0, 2 * Pi);
		const float speed = Random(speedLo, speedHi);
		Particle p;
		p.pos = pos;
		p.vel = { std::cos(angle) * speed, std::sin(angle) * speed * 0.5F };
		p.vz = Random(vzLo, vzHi);
		p.gravity = gravity;
		p.drag = drag;
		p.life = Random(lifeLo, lifeHi);
		p.size0 = size0;
		p.size1 = size1;
		p.c0 = c0;
		p.c1 = c1;
		p.alpha = alpha;
		p.shape = shape;
		AddParticle(p);
	}
}

/**
 * @brief How a kind of debris moves: its weight, how it bounces off the floor and walls, and how long it lies still.
 * Heights and the fall are in pixels, movement over the floor in tiles.
 */
struct DebrisPhysics {
	/** @brief Its fall, in pixels a second each second. */
	float gravity;
	/** @brief The share of its downward speed it bounces back up with. */
	float restitution;
	/** @brief The share of its speed over the floor each bounce takes away. */
	float friction;
	/** @brief How fast it slows sliding on the floor, in tiles a second each second. */
	float slide;
	/** @brief The share of its speed it keeps off a wall. */
	float wall;
	/** @brief How long it lies still before it's gone, fading over the last of it, in ms. */
	float linger;
	/** @brief The most bounces before it stops (a spark is gone at its last). */
	int bounces;
};

constexpr DebrisPhysics RubblePhysics { 980, 0.38F, 0.35F, 9, 0.45F, 1100, 3 };
constexpr DebrisPhysics SparkPhysics { 760, 0.55F, 0.25F, 14, 0.6F, 0, 2 };
constexpr DebrisPhysics DropletPhysics { 1100, 0.18F, 0.6F, 12, 0.15F, 900, 1 };
/** @brief A landing slower than this, in pixels a second, doesn't bounce. */
constexpr float DebrisMinBounce = 50;
/** @brief The longest physics step, in ms: a long frame is cut into steps this short, so a slow frame rate moves alike. */
constexpr float DebrisStepMs = 8;
/** @brief How long a piece of rubble or a drop may last at most, should it never come to rest, in ms. */
constexpr float DebrisMaxLife = 4000;

const DebrisPhysics &PhysicsOf(DebrisKind kind)
{
	switch (kind) {
	case DebrisKind::Spark: return SparkPhysics;
	case DebrisKind::Droplet: return DropletPhysics;
	default: return RubblePhysics;
	}
}

/** @brief A piece of debris: a point on the floor in tile units, its height above it in pixels, and how it moves. */
/** @brief The Atmosphere option's marks (idea 12): keeps a settled drop of blood on the floor; false when marks are off. */
bool KeepBloodMark(Vec pos, float size, Rgb colour);
/** @brief Fire leaves soot and cold frost where it strikes (idea 12), and any hit stirs the dust up (idea 2). */
void MarkStrike(Vec pos, Element element, float size);

struct DebrisPiece {
	float x, y;
	float vx, vy;
	float z;
	float vz;
	float angle;
	float spin;
	float size;
	float age = 0;
	float life;
	/** @brief When it came to rest, or below 0 while it moves. */
	float restAt = -1;
	Rgb colour;
	DebrisKind kind;
	bool grounded = false;
	uint8_t bounces = 0;
	uint8_t wallHits = 0;
	uint8_t corners;
	uint32_t seed;
};

/** @brief The debris, oldest first; room for MaxDebris is kept, so a throw never allocates. */
std::vector<DebrisPiece> Debris;

/** @brief The debris' own dice, apart from the other effects' and never the game's seeded RNG. */
uint32_t DebrisSeed = 0x2545F491U;

float DebrisRandom(float lo, float hi)
{
	DebrisSeed ^= DebrisSeed << 13;
	DebrisSeed ^= DebrisSeed >> 17;
	DebrisSeed ^= DebrisSeed << 5;
	return lo + (hi - lo) * static_cast<float>(DebrisSeed & 0xFFFFFF) / static_cast<float>(0xFFFFFF);
}

/** @brief A point on the floor in tile units from world pixels: the inverse of TileCentre. */
void WorldToFloor(Vec world, float &x, float &y)
{
	x = (world.x / 32 + world.y / 16) / 2;
	y = (world.y / 16 - world.x / 32) / 2;
}

Vec FloorToWorld(float x, float y)
{
	return { (x - y) * 32, (x + y) * 16 };
}

/** @brief Whether a point on the floor is in a wall (or off the map): the dungeon's solid tiles, only read. */
bool DebrisSolidAt(float x, float y)
{
	const Point tile { static_cast<int>(std::floor(x + 0.5F)), static_cast<int>(std::floor(y + 0.5F)) };
	return !InDungeonBounds(tile) || IsTileSolid(tile);
}

/** @brief How many pieces of a throw to make: the base count by the Effect Intensity, none with the option off. */
int DebrisCount(float base)
{
	if (!DebrisEnabled())
		return 0;
	return std::max(1, static_cast<int>(base * Intensity() + 0.5F));
}

void ThrowDebris(DebrisKind kind, float x, float y, float z, float vx, float vy, float vz, float size, float life, Rgb colour)
{
	if (DebrisSolidAt(x, y))
		return;
	if (Debris.capacity() < MaxDebris)
		Debris.reserve(MaxDebris);
	// Full: the oldest piece makes way.
	if (Debris.size() >= MaxDebris)
		Debris.erase(Debris.begin());
	DebrisPiece piece;
	piece.x = x;
	piece.y = y;
	piece.vx = vx;
	piece.vy = vy;
	piece.z = z;
	piece.vz = vz;
	piece.angle = DebrisRandom(0, 2 * Pi);
	piece.spin = DebrisRandom(-14, 14);
	piece.size = size;
	piece.life = life;
	piece.colour = colour;
	piece.kind = kind;
	piece.corners = static_cast<uint8_t>(4 + static_cast<int>(DebrisRandom(0, 2.99F)));
	piece.seed = static_cast<uint32_t>(DebrisRandom(1, 16777215));
	Debris.push_back(piece);
}

/** @brief A direction over the floor and a speed in tiles a second, as a velocity. */
void FloorVelocity(float angle, float speed, float &vx, float &vy)
{
	vx = std::cos(angle) * speed;
	vy = std::sin(angle) * speed;
}

/** @brief Chips of dark stone knocked out of the floor round a point, landing within about the reach (in tiles). */
void ThrowRubble(Vec at, float reach, int count)
{
	float cx;
	float cy;
	WorldToFloor(at, cx, cy);
	for (int i = 0; i < count; i++) {
		const float angle = DebrisRandom(0, 2 * Pi);
		const float from = DebrisRandom(0, 0.35F) * reach;
		float vx;
		float vy;
		FloorVelocity(angle, DebrisRandom(0.5F, 1.1F) * reach, vx, vy);
		// Stone, a little lighter or darker piece by piece.
		const float shade = DebrisRandom(0.8F, 1.15F);
		const Rgb stone { static_cast<uint8_t>(82 * shade), static_cast<uint8_t>(74 * shade), static_cast<uint8_t>(64 * shade) };
		ThrowDebris(DebrisKind::Rubble, cx + std::cos(angle) * from, cy + std::sin(angle) * from, DebrisRandom(2, 10), vx, vy, DebrisRandom(200, 340), DebrisRandom(2.2F, 4.2F), DebrisMaxLife, stone);
	}
}

/** @brief Bright sparks struck off steel at body height, bouncing once or twice before they're gone. */
void ThrowSparks(Vec at, int count)
{
	float cx;
	float cy;
	WorldToFloor(at, cx, cy);
	for (int i = 0; i < count; i++) {
		float vx;
		float vy;
		FloorVelocity(DebrisRandom(0, 2 * Pi), DebrisRandom(1.5F, 3.5F), vx, vy);
		ThrowDebris(DebrisKind::Spark, cx, cy, DebrisRandom(18, 28), vx, vy, DebrisRandom(60, 220), DebrisRandom(1.2F, 1.8F), DebrisRandom(260, 460), { 255, 214, 140 });
	}
}

/** @brief Dark drops of blood flung from a body: they arc, bounce a little and lie a moment where they stop. */
void ThrowDroplets(Vec at, float speed, int count)
{
	float cx;
	float cy;
	WorldToFloor(at, cx, cy);
	for (int i = 0; i < count; i++) {
		float vx;
		float vy;
		FloorVelocity(DebrisRandom(0, 2 * Pi), DebrisRandom(0.6F, 2.F) * speed, vx, vy);
		const float shade = DebrisRandom(0.85F, 1.1F);
		const Rgb blood { static_cast<uint8_t>(104 * shade), static_cast<uint8_t>(10 * shade), static_cast<uint8_t>(12 * shade) };
		ThrowDebris(DebrisKind::Droplet, cx, cy, DebrisRandom(14, 28), vx, vy, DebrisRandom(120, 260), DebrisRandom(1.3F, 2.2F), DebrisMaxLife, blood);
	}
}

/** @brief Pale chips of bone knocked off an undead body: rubble's physics in bone's colour, never pure white. */
void ThrowBoneChips(Vec at, float speed, int count)
{
	float cx;
	float cy;
	WorldToFloor(at, cx, cy);
	for (int i = 0; i < count; i++) {
		float vx;
		float vy;
		FloorVelocity(DebrisRandom(0, 2 * Pi), DebrisRandom(0.6F, 2.F) * speed, vx, vy);
		const float shade = DebrisRandom(0.85F, 1.05F);
		const Rgb bone { static_cast<uint8_t>(214 * shade), static_cast<uint8_t>(204 * shade), static_cast<uint8_t>(180 * shade) };
		ThrowDebris(DebrisKind::Rubble, cx, cy, DebrisRandom(14, 28), vx, vy, DebrisRandom(140, 280), DebrisRandom(1.6F, 2.8F), DebrisMaxLife, bone);
	}
}

/** @brief The monster standing on a tile (or moving into or out of it), if any. */
const Monster *MonsterOn(Point tile)
{
	if (!InDungeonBounds(tile))
		return nullptr;
	const int id = dMonster[tile.x][tile.y];
	if (id == 0)
		return nullptr;
	return &Monsters[std::abs(id) - 1];
}

/** @brief What flies off a hurt or dying body: dark drops of blood, or chips of bone off the undead (skeletons don't bleed). */
void ThrowGore(Vec at, const Monster *monster, float speed, int count)
{
	if (monster != nullptr && monster->data().monsterClass == MonsterClass::Undead)
		ThrowBoneChips(at, speed, count);
	else
		ThrowDroplets(at, speed, count);
}

/** @brief Whether the monster on a tile wears armour enough for steel to spark on it (and its armour isn't broken). */
bool ArmouredAt(Point tile)
{
	const Monster *monster = MonsterOn(tile);
	return monster != nullptr && monster->poe2.armourBreakTicks == 0 && MonsterArmourPercent(*monster) > LightArmourMaxPercent;
}

/** @brief Moves a piece over the floor for a step, turning it back off any wall it runs into. */
void MoveOverFloor(DebrisPiece &piece, float dt, float wall)
{
	const float nx = piece.x + piece.vx * dt;
	const float ny = piece.y + piece.vy * dt;
	if (!DebrisSolidAt(nx, ny)) {
		piece.x = nx;
		piece.y = ny;
		return;
	}
	// The wall's side it crossed: walls follow the tiles, so a side is one axis. Running into a corner turns both.
	bool hitX = DebrisSolidAt(nx, piece.y);
	bool hitY = DebrisSolidAt(piece.x, ny);
	if (!hitX && !hitY)
		hitX = hitY = true;
	if (hitX)
		piece.vx = -piece.vx * wall;
	else
		piece.x = nx;
	if (hitY)
		piece.vy = -piece.vy * wall;
	else
		piece.y = ny;
	// Scraping along the wall slows it too.
	if (hitX != hitY) {
		if (hitX)
			piece.vy *= 0.85F;
		else
			piece.vx *= 0.85F;
	}
	piece.spin = -piece.spin * wall;
	if (piece.wallHits < 255)
		piece.wallHits++;
}

/** @brief One physics step of a piece, dt in seconds: falling and bouncing, sliding to a stop, and the walls. */
void StepDebris(DebrisPiece &piece, float dt)
{
	const DebrisPhysics &physics = PhysicsOf(piece.kind);
	if (!piece.grounded) {
		piece.vz -= physics.gravity * dt;
		piece.z += piece.vz * dt;
		if (piece.z <= 0) {
			piece.z = 0;
			const float landing = -piece.vz;
			if (landing > DebrisMinBounce && piece.bounces < physics.bounces) {
				piece.vz = landing * physics.restitution;
				piece.vx *= 1 - physics.friction;
				piece.vy *= 1 - physics.friction;
				piece.spin *= 0.6F;
				piece.bounces++;
			} else {
				piece.vz = 0;
				piece.grounded = true;
				// A spark dies out on the floor.
				if (piece.kind == DebrisKind::Spark)
					piece.life = std::min(piece.life, piece.age + 40);
			}
		}
	} else {
		const float speed = std::sqrt(piece.vx * piece.vx + piece.vy * piece.vy);
		const float slow = physics.slide * dt;
		if (speed <= slow || speed < 0.02F) {
			piece.vx = 0;
			piece.vy = 0;
			piece.spin = 0;
			piece.restAt = piece.age;
			// A drop of blood that stays: the floor keeps it as a mark, drying darker, and the drop itself goes.
			if (piece.kind == DebrisKind::Droplet && KeepBloodMark(FloorToWorld(piece.x, piece.y), piece.size * 1.4F, piece.colour))
				piece.life = piece.age;
			return;
		}
		piece.vx *= (speed - slow) / speed;
		piece.vy *= (speed - slow) / speed;
	}
	MoveOverFloor(piece, dt, physics.wall);
	piece.angle += piece.spin * dt;
}

/** @brief How opaque a piece is now: a spark fades over its short life, the rest over the end of their linger. */
float DebrisAlpha(const DebrisPiece &piece)
{
	if (piece.kind == DebrisKind::Spark) {
		const float t = std::clamp(piece.age / piece.life, 0.F, 1.F);
		return 1 - t * t;
	}
	const float end = std::min(piece.life, piece.restAt >= 0 ? piece.restAt + PhysicsOf(piece.kind).linger : piece.life);
	const float fade = PhysicsOf(piece.kind).linger * 0.6F;
	return std::clamp((end - piece.age) / std::max(fade, 1.F), 0.F, 1.F);
}

/** @brief Whether a piece is gone: a spark at the end of its life, the rest once they've lain their linger out. */
bool DebrisGone(const DebrisPiece &piece)
{
	if (piece.age >= piece.life)
		return true;
	return piece.restAt >= 0 && piece.age >= piece.restAt + PhysicsOf(piece.kind).linger;
}

/** @brief Moves the debris on by the frame's time, in steps of at most DebrisStepMs so any frame rate moves alike. */
void AdvanceDebris(float ms)
{
	if (Debris.empty())
		return;
	const int steps = std::clamp(static_cast<int>(std::ceil(ms / DebrisStepMs)), 1, 256);
	const float stepMs = ms / static_cast<float>(steps);
	for (DebrisPiece &piece : Debris) {
		if (piece.restAt >= 0) {
			piece.age += ms;
			continue;
		}
		for (int i = 0; i < steps; i++) {
			piece.age += stepMs;
			if (piece.restAt < 0)
				StepDebris(piece, stepMs / 1000.F);
		}
	}
	std::erase_if(Debris, DebrisGone);
}

void AddRing(Vec pos, float r0, float r1, float life, float width, Rgb colour, float alpha, bool disc, bool ground, bool dark = false, float jitter = 0)
{
	Ring ring;
	ring.pos = pos;
	ring.r0 = r0;
	ring.r1 = r1;
	ring.life = life;
	ring.width = width;
	ring.colour = colour;
	ring.alpha = alpha;
	ring.disc = disc;
	ring.ground = ground;
	ring.dark = dark;
	ring.jitter = jitter;
	ring.seed = NextRandom() | 1;
	if (const SkillLook *look = CurrentSkillLook(); look != nullptr) {
		ring.r0 *= look->size;
		ring.r1 *= look->size;
		ring.width *= look->size;
		ring.life *= Lifetime(*look);
		ring.alpha *= look->brightness;
		if (!dark)
			ring.colour = Tinted(ring.colour, *look);
	}
	Rings.push_back(ring);
}

void AddBolt(Vec from, Vec to, float life, float width, const Colours &colours)
{
	if (const SkillLook *look = CurrentSkillLook(); look != nullptr) {
		Bolts.push_back({ from, to, 0, life * Lifetime(*look), width * look->size, Tinted(colours, *look), NextRandom() | 1, 0 });
		return;
	}
	Bolts.push_back({ from, to, 0, life, width, colours, NextRandom() | 1, 0 });
}

/** @brief Cracks in a skill's look: longer lasting and recoloured (their reach is set when they're drawn out). */
void AddCrack(Crack &&crack)
{
	if (const SkillLook *look = CurrentSkillLook(); look != nullptr) {
		crack.life *= look->length;
		crack.glow = Tinted(crack.glow, *look);
	}
	Cracks.push_back(std::move(crack));
}

void AddSweep(Sweep sweep)
{
	if (const SkillLook *look = CurrentSkillLook(); look != nullptr) {
		sweep.radius *= look->size;
		sweep.life *= Lifetime(*look);
		// A sweep waiting its turn waits less when played faster.
		sweep.age /= look->speed;
		sweep.colours = Tinted(sweep.colours, *look);
		sweep.alpha *= look->brightness;
	}
	Sweeps.push_back(sweep);
}

/** @brief Branching cracks spreading from a point, each segment jittered. */
void AddCracks(Vec pos, float length, int branches, Rgb glow, float life)
{
	if (const SkillLook *look = CurrentSkillLook(); look != nullptr)
		length *= look->size;
	Crack crack;
	crack.pos = pos;
	crack.life = life;
	crack.glow = glow;
	for (int b = 0; b < branches; b++) {
		float angle = (2 * Pi * b) / branches + Random(-0.3F, 0.3F);
		Vec at {};
		float remaining = length * Random(0.6F, 1.F);
		while (remaining > 0) {
			const float step = Random(8, 16);
			angle += Random(-0.5F, 0.5F);
			const Vec next = at + Vec { std::cos(angle) * step, std::sin(angle) * step * 0.5F };
			crack.segments.push_back({ at, next });
			// A side split now and then.
			if (Random(0, 1) < 0.18F) {
				const float side = angle + (Random(0, 1) < 0.5F ? 0.9F : -0.9F);
				const Vec end = next + Vec { std::cos(side) * step * 1.4F, std::sin(side) * step * 0.7F };
				crack.segments.push_back({ next, end });
			}
			at = next;
			remaining -= step;
		}
	}
	AddCrack(std::move(crack));
}

void FireImpact(Vec pos, float size, const Colours &c)
{
	AddRing(pos + Vec { 0, -16 }, 0, 26 * size, 140, 0, c.core, 1.F, true, false);
	AddRing(pos, TileRadius * 0.4F * size, TileRadius * 1.8F * size, 450, 0, c.mid, 0.55F, true, true);
	AddRing(pos, 0, TileRadius * 1.5F * size, 260, 4, c.mid, 0.9F, false, true);
	Spray(pos, Scaled(40 * size), 60, 220 * size, 400, 1100, Shape::Dot, c.core, c.edge, 3.5F, 0.5F, 80, 260, 260, 1.6F, 1);
	Spray(pos, Scaled(10 * size), 10, 50, 900, 1600, Shape::Puff, { 55, 45, 40 }, { 25, 22, 20 }, 10 * size, 26 * size, 30, 70, -10, 0.6F, 0.45F);
	if (size >= 1)
		AddRing(pos, TileRadius * 1.2F * size, TileRadius * 1.2F * size, 4500, 0, { 0, 0, 0 }, 0.45F, true, true, true, 0.25F);
}

void ColdImpact(Vec pos, float size, const Colours &c)
{
	AddRing(pos + Vec { 0, -16 }, 0, 24 * size, 120, 0, c.core, 0.9F, true, false);
	AddRing(pos, 0, TileRadius * 1.6F * size, 220, 3, c.mid, 1.F, false, true, false, 0.12F);
	AddRing(pos, TileRadius * 0.5F * size, TileRadius * 1.5F * size, 500, 0, c.mid, 0.4F, true, true);
	Spray(pos, Scaled(26 * size), 120, 300 * size, 350, 700, Shape::Shard, c.core, c.mid, 7, 2, 60, 200, 500, 1.F, 1);
	Spray(pos, Scaled(8 * size), 10, 40, 900, 1400, Shape::Puff, { 150, 190, 220 }, { 90, 120, 160 }, 12 * size, 30 * size, 10, 30, 0, 0.5F, 0.25F);
	AddRing(pos, TileRadius * 1.3F * size, TileRadius * 1.3F * size, 4000, 0, { 170, 220, 255 }, 0.12F, true, true, false, 0.2F);
}

void LightningImpact(Vec pos, float size, const Colours &c)
{
	AddRing(pos + Vec { 0, -16 }, 0, 30 * size, 100, 0, c.core, 1.F, true, false);
	AddRing(pos, TileRadius * size, TileRadius * 2.F * size, 300, 0, c.mid, 0.5F, true, true);
	const int bolts = std::max(2, Scaled(4 * size));
	for (int i = 0; i < bolts; i++) {
		const float angle = Random(0, 2 * Pi);
		const float length = Random(40, 90) * size;
		AddBolt(pos + Vec { 0, -16 }, pos + Vec { std::cos(angle) * length, std::sin(angle) * length * 0.5F - 16 }, Random(120, 220), 2.5F, c);
	}
	Spray(pos, Scaled(24 * size), 150, 400 * size, 150, 400, Shape::Streak, c.core, c.edge, 2, 1, 50, 200, 400, 2.F, 1);
}

void PhysicalImpact(Vec pos, float size, const Colours &c)
{
	AddRing(pos + Vec { 0, -14 }, 0, 18 * size, 90, 0, c.core, 0.8F, true, false);
	AddRing(pos, 0, TileRadius * 1.2F * size, 250, 8 * size, { 120, 100, 80 }, 0.5F, false, true, true);
	Spray(pos, Scaled(10 * size), 60, 160 * size, 500, 900, Shape::Chunk, { 70, 58, 45 }, { 40, 34, 28 }, 3, 3, 120, 260, 700, 0.5F, 1);
	Spray(pos, Scaled(10 * size), 20, 70, 600, 1100, Shape::Puff, { 110, 95, 75 }, { 70, 60, 50 }, 8 * size, 22 * size, 10, 40, 0, 0.8F, 0.35F);
	Spray(pos, Scaled(10 * size), 100, 260, 120, 260, Shape::Streak, c.core, c.mid, 1.5F, 0.5F, 40, 160, 300, 1.F, 1);
}

void ChaosImpact(Vec pos, float size, const Colours &c)
{
	AddRing(pos + Vec { 0, -16 }, 0, 26 * size, 160, 0, { 30, 0, 30 }, 0.7F, true, false, true);
	AddRing(pos, 0, TileRadius * 1.4F * size, 300, 3, c.mid, 0.8F, false, true, false, 0.08F);
	AddRing(pos, TileRadius * 0.5F * size, TileRadius * 1.6F * size, 600, 0, c.edge, 0.45F, true, true);
	Spray(pos, Scaled(24 * size), 20, 90, 700, 1400, Shape::Dot, c.mid, c.edge, 4, 1, 40, 120, -40, 1.2F, 0.9F);
	Spray(pos, Scaled(8 * size), 10, 40, 900, 1500, Shape::Puff, { 50, 20, 60 }, { 20, 10, 25 }, 12 * size, 28 * size, 10, 40, 0, 0.6F, 0.4F);
}

void HolyImpact(Vec pos, float size, const Colours &c)
{
	AddRing(pos + Vec { 0, -16 }, 0, 30 * size, 160, 0, c.core, 1.F, true, false);
	AddRing(pos, 0, TileRadius * 1.6F * size, 300, 3, c.mid, 1.F, false, true);
	AddRing(pos, TileRadius * 0.6F * size, TileRadius * 1.8F * size, 500, 0, c.mid, 0.5F, true, true);
	for (int i = 0; i < Scaled(14 * size); i++) {
		Particle p;
		p.pos = pos + Vec { Random(-20, 20) * size, Random(-10, 10) * size };
		p.vz = Random(160, 320);
		p.life = Random(400, 800);
		p.size0 = 2.5F;
		p.size1 = 0.5F;
		p.c0 = c.core;
		p.c1 = c.edge;
		p.shape = Shape::Streak;
		AddParticle(p);
	}
}

void BloodImpact(Vec pos, float size, const Colours &c)
{
	AddRing(pos + Vec { 0, -16 }, 0, 18 * size, 120, 0, c.mid, 0.7F, true, false);
	Spray(pos, Scaled(22 * size), 60, 200 * size, 400, 800, Shape::Chunk, { 150, 10, 10 }, { 70, 0, 0 }, 2.5F, 2, 80, 220, 700, 0.5F, 1);
	AddRing(pos, TileRadius * 0.6F * size, TileRadius * 0.9F * size, 3500, 0, { 70, 0, 0 }, 0.5F, true, true, true, 0.35F);
	// A big bloody hit flings a few drops that bounce and settle (chips of bone off the undead).
	if (size >= 0.8F) {
		float x;
		float y;
		WorldToFloor(pos, x, y);
		ThrowGore(pos, MonsterOn({ static_cast<int>(std::floor(x + 0.5F)), static_cast<int>(std::floor(y + 0.5F)) }), 1.F, DebrisCount(3 * size));
	}
}

/** @brief Bone shattering: a dull pale flash, a ring of dust thrown out over the floor, bone chips, splinters and dust. */
void BoneImpact(Vec pos, float size, const Colours &c)
{
	AddRing(pos + Vec { 0, -14 }, 0, 16 * size, 90, 0, c.core, 0.5F, true, false);
	AddRing(pos, 0, TileRadius * 1.3F * size, 320, 10 * size, { 135, 120, 96 }, 0.5F, false, true, true);
	Spray(pos, Scaled(14 * size), 70, 190 * size, 550, 950, Shape::Chunk, { 238, 230, 208 }, { 168, 152, 126 }, 2.6F, 2.2F, 140, 300, 800, 0.4F, 1);
	Spray(pos, Scaled(12 * size), 15, 60, 700, 1300, Shape::Puff, { 150, 138, 118 }, { 95, 86, 72 }, 9 * size, 26 * size, 10, 40, 0, 0.8F, 0.4F);
	Spray(pos, Scaled(6 * size), 120, 280, 120, 240, Shape::Shard, c.core, c.mid, 4, 1, 60, 180, 500, 1.F, 0.6F);
}

/** @brief Venom splashing: a sickly flash, a ring of droplets thrown low over the floor, a puff of green gas and a wet stain. */
void PoisonImpact(Vec pos, float size, const Colours &c)
{
	AddRing(pos + Vec { 0, -14 }, 0, 20 * size, 130, 0, c.core, 0.6F, true, false);
	AddRing(pos, 0, TileRadius * 1.3F * size, 300, 4, c.mid, 0.7F, false, true, false, 0.1F);
	Spray(pos + Vec { 0, -10 }, Scaled(20 * size), 50, 170 * size, 450, 850, Shape::Dot, c.core, c.edge, 2.6F, 1.2F, 90, 220, 650, 0.6F, 0.9F);
	Spray(pos, Scaled(8 * size), 8, 40, 900, 1500, Shape::Puff, { 118, 158, 44 }, { 60, 84, 26 }, 10 * size, 30 * size, 10, 40, -8, 0.6F, 0.35F);
	AddRing(pos, TileRadius * 0.5F * size, TileRadius * 0.8F * size, 3000, 0, { 46, 66, 14 }, 0.45F, true, true, true, 0.3F);
}

/** @brief The glow in cracks an element's slam or fissure tears open: embers for a plain blow, a dull dust for bone. */
Rgb CrackGlow(Element element, const Colours &c)
{
	switch (element) {
	case Element::Physical:
		return { 255, 140, 50 };
	case Element::Bone:
		return { 150, 130, 100 };
	default:
		return c.mid;
	}
}

/** @brief The world position of a missile's sprite centre. */
Vec MissileCentre(const Missile &missile)
{
	const Vec offset { static_cast<float>(missile.position.offsetForRendering.deltaX), static_cast<float>(missile.position.offsetForRendering.deltaY) };
	return TileCentre(missile.position.tileForRendering) + offset + Vec { 0, 16 - missile._miAnimWidth / 2.F };
}

/**
 * @brief Where an arrow's head is drawn, from its direction frame (one per Direction16): its shaft sits 12 pixels above the
 * sprite's centre, so a glow at the centre showed under the arrow (Curtis 2026-10-20).
 */
Vec ArrowTip(const Missile &missile)
{
	static constexpr std::array<Vec, 16> Tips { {
	    { -7, 4 }, { -19, 2 }, { -29, -2 }, { -35, -8 }, { -35, -14 }, { -31, -20 }, { -22, -25 }, { -10, -28 },
	    { 3, -28 }, { 16, -26 }, { 26, -22 }, { 31, -16 }, { 32, -9 }, { 28, -3 }, { 19, 1 }, { 7, 4 },
	} };
	return MissileCentre(missile) + Tips[std::clamp(missile._miAnimFrame - 1, 0, 15)];
}

bool IsArrowGraphic(MissileGraphicID graphic)
{
	return IsAnyOf(graphic, MissileGraphicID::Arrow, MissileGraphicID::FireArrow, MissileGraphicID::LightningArrow);
}

/** @brief Where a flying missile's glow and trail start: an arrow's tip, or the centre of a bolt or ball. */
Vec HeadOf(const Missile &missile)
{
	return IsArrowGraphic(missile._miAnimType) ? ArrowTip(missile) : MissileCentre(missile);
}

struct GraphicLook {
	Element element;
	/** @brief 0: not an effect of ours; otherwise the burst's size when it appears. */
	float burst;
	/** @brief A projectile: a glowing head and a trail. */
	bool projectile;
};

GraphicLook LookOf(MissileGraphicID graphic)
{
	using G = MissileGraphicID;
	switch (graphic) {
	case G::Fireball:
	case G::FireArrow:
	case G::MagmaBall:
	case G::OrangeFlare:
		return { Element::Fire, 0, true };
	case G::MagmaBallExplosion:
	case G::FireArrowExplosion:
	case G::OrangeFlareExplosion:
		return { Element::Fire, 1, false };
	case G::BigExplosion:
	case G::ApocalypseBoom:
	case G::DiabloApocalypseBoom:
		return { Element::Fire, 1.7F, false };
	case G::Inferno:
		return { Element::Fire, 0.6F, false };
	case G::ChargedBolt:
	case G::LightningArrow:
	case G::YellowFlare:
	case G::BloodStarYellow:
		return { Element::Lightning, 0, true };
	case G::Lightning:
	case G::ThinLightning:
		return { Element::Lightning, 0.8F, false };
	case G::YellowFlareExplosion:
	case G::BloodStarYellowExplosion:
		return { Element::Lightning, 1, false };
	case G::BlueFlare:
	case G::BlueFlare2:
	case G::BloodStarBlue:
		return { Element::Cold, 0, true };
	case G::BlueFlareExplosion:
	case G::BlueFlareExplosion2:
	case G::BloodStarBlueExplosion:
		return { Element::Cold, 1, false };
	case G::StoneCurseShatter:
		return { Element::Physical, 0.9F, false };
	case G::HolyBolt:
		return { Element::Holy, 0, true };
	case G::HolyBoltExplosion:
	case G::FlashBottom:
		return { Element::Holy, 1, false };
	case G::Acid:
	case G::BoneSpirit:
	case G::BloodStar:
		return { Element::Chaos, 0, true };
	case G::AcidSplat:
	case G::BloodStarExplosion:
	case G::Etherealize:
		return { Element::Chaos, 0.9F, false };
	case G::RedFlare:
	case G::BloodStarRed:
		return { Element::Blood, 0, true };
	case G::RedFlareExplosion:
	case G::BloodStarRedExplosion:
		return { Element::Blood, 0.8F, false };
	case G::Arrow:
		return { Element::Physical, 0, true };
	default:
		return { Element::Physical, 0, false };
	}
}

void ImpactAt(Vec pos, Element element, float size)
{
	MarkStrike(pos, element, size);
	const Colours c = ColoursOf(element);
	switch (element) {
	case Element::Fire: FireImpact(pos, size, c); break;
	case Element::Cold: ColdImpact(pos, size, c); break;
	case Element::Lightning: LightningImpact(pos, size, c); break;
	case Element::Chaos: ChaosImpact(pos, size, c); break;
	case Element::Holy:
	case Element::Arcane: HolyImpact(pos, size, element == Element::Arcane ? ColoursOf(Element::Arcane) : c); break;
	case Element::Blood: BloodImpact(pos, size, c); break;
	case Element::Physical: PhysicalImpact(pos, size, c); break;
	case Element::Bone: BoneImpact(pos, size, c); break;
	case Element::Poison: PoisonImpact(pos, size, c); break;
	}
}

void SparksAt(Vec pos, Element element, float size)
{
	const Colours c = ColoursOf(element);
	const Rgb core = element == Element::Physical ? Rgb { 255, 240, 200 } : c.core;
	const Rgb mid = element == Element::Physical ? Rgb { 255, 180, 90 } : c.mid;
	AddRing(pos + Vec { 0, -16 }, 0, 14 * size, 80, 0, core, 0.9F, true, false);
	AddRing(pos + Vec { 0, -16 }, 4, 20 * size, 140, 2, mid, 0.6F, false, false);
	Spray(pos + Vec { 0, -16 }, Scaled(14 * size), 120, 320 * size, 100, 260, Shape::Streak, core, mid, 1.5F, 0.5F, 30, 140, 500, 1.5F, 1);
}

/** @brief Steel striking (a sword, an axe, an arrowhead): a brief pale flash and a few short white-grey sparks off the edge. */
void SteelHitAt(Vec pos)
{
	const Vec at = pos + Vec { 0, -16 };
	AddRing(at, 0, 11, 70, 0, { 240, 238, 232 }, 0.45F, true, false);
	Spray(at, Scaled(6), 90, 230, 70, 150, Shape::Streak, { 250, 248, 242 }, { 150, 148, 145 }, 1.2F, 0.4F, 30, 120, 500, 2.F, 0.8F);
}

/** @brief The trail particles a projectile leaves behind it each frame. */
void EmitTrail(Trail &trail, Vec head, float ms)
{
	const Colours c = ColoursOf(trail.element);
	if (trail.arrow && trail.element == Element::Physical) {
		// A thin pale streak of air torn open behind the arrow.
		trail.emit += 40 * Intensity() * ms / 1000.F;
		while (trail.emit >= 1) {
			trail.emit -= 1;
			Particle p;
			p.pos = head + Vec { Random(-2, 2), Random(-1, 1) };
			p.vel = { Random(-10, 10), Random(-5, 5) };
			p.life = Random(120, 240);
			p.shape = Shape::Streak;
			p.c0 = { 255, 245, 220 };
			p.c1 = { 150, 130, 100 };
			p.size0 = 1.5F;
			p.size1 = 0.5F;
			p.drag = 3.F;
			p.alpha = 0.7F;
			AddParticle(p);
		}
		return;
	}
	if (trail.arrow && trail.element == Element::Poison) {
		// Venom clinging to the arrowhead: beads that wink out within a few frames and now and then a drop falling off the
		// tip, so the green stays on the head with only a short, faint streak behind it. The general poison trail's drips
		// started above the arrow and lived half a second, and its vapour almost a second: a fast arrow left them strewn
		// far behind and beside it (Curtis, Rogue run 2: the green should be "closer to the tip of the arrow").
		trail.emit += 60 * Intensity() * ms / 1000.F;
		while (trail.emit >= 1) {
			trail.emit -= 1;
			Particle p;
			p.c0 = c.core;
			p.c1 = c.mid;
			if (NextRandom() % 4 == 0) {
				// A drop forms on the tip and falls a few pixels before it's gone.
				const float fall = Random(6, 10);
				p.pos = head + Vec { Random(-1, 1), fall };
				p.z = fall;
				p.vz = -50;
				p.gravity = 300;
				p.life = Random(60, 100);
				p.size0 = 1.6F;
				p.size1 = 1.1F;
				p.c0 = c.mid;
				p.c1 = c.edge;
				p.alpha = 0.8F;
			} else {
				p.pos = head + Vec { Random(-1.5F, 1.5F), Random(-1, 1) };
				p.vel = { Random(-6, 6), Random(-3, 3) };
				p.life = Random(40, 80);
				p.size0 = 1.8F;
				p.size1 = 0.5F;
				p.alpha = 0.55F;
			}
			AddParticle(p);
		}
		return;
	}
	if (trail.style != TrailStyle::Plain && trail.count >= 1) {
		const Vec back = trail.count >= 2 ? trail.points[0] - trail.points[1] : Vec { 1, 0 };
		const float length = std::max(Length(back), 0.01F);
		const Vec side { -back.y / length, back.x / length };
		trail.emit += 40 * Intensity() * ms / 1000.F;
		while (trail.emit >= 1) {
			trail.emit -= 1;
			Particle p;
			p.c0 = c.core;
			p.c1 = c.edge;
			p.alpha = 0.9F;
			switch (trail.style) {
			case TrailStyle::Ribbon: {
				// Two wisps winding around the path; left behind, they draw a twisted ribbon.
				const float turn = AmbientTime * 0.025F;
				const float sign = NextRandom() % 2 == 0 ? 1.F : -1.F;
				p.pos = head + side * (sign * 9 * std::sin(turn)) + Vec { 0, sign * 4 * std::cos(turn) };
				p.life = Random(260, 420);
				p.size0 = 2.4F;
				p.size1 = 0.6F;
				p.c0 = c.mid;
				break;
			}
			case TrailStyle::Drip:
				p.pos = head + Vec { Random(-4, 4), Random(-2, 2) };
				p.vel = { Random(-8, 8), Random(70, 130) };
				p.life = Random(220, 380);
				p.size0 = 2.2F;
				p.size1 = 1.2F;
				p.c0 = { 210, 255, 90 };
				p.c1 = { 70, 140, 20 };
				break;
			case TrailStyle::Magma:
				if (NextRandom() % 3 == 0) {
					p.pos = head + Vec { Random(-4, 4), 0 };
					p.vz = Random(8, 20);
					p.life = Random(900, 1500);
					p.size0 = 5;
					p.size1 = 16;
					p.c0 = { 45, 32, 28 };
					p.c1 = { 22, 18, 16 };
					p.alpha = 0.3F;
					p.shape = Shape::Puff;
				} else {
					p.pos = head + Vec { Random(-5, 5), Random(-3, 3) };
					p.vel = { Random(-20, 20), Random(40, 110) };
					p.life = Random(250, 500);
					p.size0 = 3;
					p.size1 = 0.6F;
					p.c0 = { 255, 200, 90 };
					p.c1 = { 180, 40, 10 };
				}
				break;
			case TrailStyle::Orb: {
				const float angle = Random(0, 2 * Pi);
				p.pos = head + Vec { std::cos(angle) * 10, std::sin(angle) * 10 };
				p.vel = Vec { std::cos(angle), std::sin(angle) } * 25;
				p.life = Random(300, 500);
				p.size0 = 1.8F;
				p.size1 = 0.3F;
				p.c0 = c.core;
				p.c1 = c.mid;
				break;
			}
			case TrailStyle::Plain:
				break;
			}
			p.size0 *= trail.scale;
			p.size1 *= trail.scale;
			AddParticle(p);
		}
		if (trail.style != TrailStyle::Magma)
			return;
	}
	float rate = 0;
	switch (trail.element) {
	case Element::Fire: rate = 45; break;
	case Element::Lightning: rate = 30; break;
	case Element::Cold: rate = 25; break;
	case Element::Chaos: rate = 20; break;
	case Element::Physical: rate = 0; break;
	case Element::Bone: rate = 30; break;
	case Element::Poison: rate = 34; break;
	default: rate = 15; break;
	}
	trail.emit += rate * Intensity() * ms / 1000.F;
	while (trail.emit >= 1) {
		trail.emit -= 1;
		Particle p;
		p.pos = head + Vec { Random(-4, 4), Random(-3, 3) };
		p.vel = { Random(-25, 25), Random(-12, 12) };
		p.life = Random(250, 600);
		p.c0 = c.mid;
		p.c1 = c.edge;
		p.drag = 2.F;
		switch (trail.element) {
		case Element::Fire:
			p.vz = Random(10, 50);
			p.gravity = -60;
			p.size0 = 3;
			p.size1 = 0.5F;
			break;
		case Element::Lightning:
			p.shape = Shape::Streak;
			p.vel = { Random(-160, 160), Random(-80, 80) };
			p.life = Random(80, 180);
			p.c0 = c.core;
			p.size0 = 1.5F;
			break;
		case Element::Cold:
			p.shape = Shape::Shard;
			p.vel = { Random(-40, 40), Random(-20, 20) };
			p.gravity = 120;
			p.size0 = 4;
			p.size1 = 1;
			p.c0 = c.core;
			break;
		case Element::Bone:
			// A bone shard sheds dust and grit, not light: soft puffs and a few falling flecks.
			if (NextRandom() % 3 != 0) {
				p.shape = Shape::Puff;
				p.vel = p.vel * 0.4F;
				p.life = Random(450, 850);
				p.size0 = 3;
				p.size1 = 10;
				p.c0 = { 175, 162, 138 };
				p.c1 = { 110, 100, 84 };
				p.alpha = 0.35F;
			} else {
				p.shape = Shape::Chunk;
				p.z = Random(4, 14);
				p.gravity = 300;
				p.size0 = 1.4F;
				p.size1 = 1.F;
				p.c0 = c.mid;
				p.c1 = c.edge;
			}
			break;
		case Element::Poison:
			// Venom drips off it and falls, and a little green vapour trails behind.
			if (NextRandom() % 4 != 0) {
				p.vel = p.vel * 0.3F;
				p.z = Random(6, 16);
				p.gravity = 260;
				p.life = Random(350, 650);
				p.size0 = 2.2F;
				p.size1 = 1.F;
				p.c0 = c.core;
				p.c1 = c.edge;
			} else {
				p.shape = Shape::Puff;
				p.vel = p.vel * 0.3F;
				p.life = Random(500, 900);
				p.size0 = 4;
				p.size1 = 12;
				p.c0 = { 120, 160, 46 };
				p.c1 = { 64, 88, 28 };
				p.alpha = 0.3F;
			}
			break;
		default:
			p.size0 = 2.5F;
			p.size1 = 0.5F;
			break;
		}
		AddParticle(p);
	}
}

void AdvanceParticles(float ms)
{
	const float s = ms / 1000.F;
	for (Particle &p : Particles) {
		p.age += ms;
		const float damp = std::max(0.F, 1 - p.drag * s);
		p.vel = p.vel * damp;
		p.pos = p.pos + p.vel * s;
		p.vz -= p.gravity * s;
		p.z += p.vz * s;
		if (p.z < 0 && p.gravity > 0) {
			p.z = 0;
			if (!p.bounced && p.vz < -40) {
				p.vz = -p.vz * 0.3F;
				p.bounced = true;
			} else {
				p.vz = 0;
				p.vel = p.vel * 0.5F;
			}
		}
	}
	std::erase_if(Particles, [](const Particle &p) { return p.age >= p.life; });
}

template <typename T>
void Age(std::vector<T> &items, float ms)
{
	for (T &item : items)
		item.age += ms;
	std::erase_if(items, [](const T &item) { return item.age >= item.life; });
}

/** @brief A splinter of ice (or bone) thrown off a crystal from a height above the ground. */
void IceSplinter(Vec pos, float z, float speed, float vz, Rgb colour, float size, float life, Rgb fade = { 90, 150, 220 })
{
	const float angle = Random(0, 2 * Pi);
	Particle p;
	p.pos = pos;
	p.vel = { std::cos(angle) * speed, std::sin(angle) * speed * 0.5F };
	p.z = z;
	p.vz = vz;
	p.gravity = 1100;
	p.drag = 0.6F;
	p.life = life;
	p.size0 = size;
	p.size1 = size * 0.4F;
	p.c0 = colour;
	p.c1 = fade;
	p.shape = Shape::Shard;
	AddParticle(p);
}

/** @brief A flake of frost drifting up off the ice like an ember off a torch. */
void FrostFlake(Vec pos, float z, float spread)
{
	Particle p;
	p.pos = pos + Vec { Random(-spread, spread), Random(-spread, spread) * 0.5F };
	p.z = z;
	p.vel = { Random(-12, 12), Random(-5, 5) };
	p.vz = Random(10, 35);
	p.gravity = -12;
	p.drag = 0.8F;
	p.life = Random(900, 1600);
	p.size0 = Random(1.3F, 2.1F);
	p.size1 = 0.4F;
	p.c0 = { 230, 244, 255 };
	p.c1 = { 120, 170, 230 };
	p.alpha = 0.9F;
	AddParticle(p);
}

/** @brief How wide a crystal is at a height up it: a pillar narrowing a little to its neck, then a point. */
float CrystalWidth(const Crystal &crystal, float y)
{
	const float neck = crystal.height * 0.74F;
	if (y <= neck)
		return crystal.width * (1 - 0.18F * y / neck);
	return crystal.width * 0.82F * std::max(0.F, 1 - (y - neck) / (crystal.height - neck));
}

void AdvanceIceSpikes(float ms)
{
	const Colours cold = ColoursOf(Element::Cold);
	const float dt = ms / 1000;
	for (IceSpikeFx &fx : IceSpikes) {
		fx.age += ms;
		const bool bone = fx.kind != SpikeKind::Ice;
		const SpikePalette pal = PaletteOf(fx.kind);
		if (bone && !fx.erupted && fx.age >= fx.wait) {
			// The ground heaves: a pale glint, a dark wave of dust, earth and ivory chips thrown up, a cloud of grit.
			fx.erupted = true;
			const float s = fx.size * (fx.kind == SpikeKind::Cage ? 1.3F : 1.F);
			AddRing(fx.pos + Vec { 0, -30 * s }, 0, 22 * s, 110, 0, { 250, 244, 228 }, 0.45F, true, false);
			AddRing(fx.pos, 0, TileRadius * 1.6F * s, 340, 10 * s, { 120, 104, 82 }, 0.5F, false, true, true);
			Spray(fx.pos, Scaled(12 * s), 60, 180, 600, 1000, Shape::Chunk, { 70, 58, 44 }, { 36, 30, 24 }, 3, 2.5F, 160, 340, 900, 0.4F, 1);
			Spray(fx.pos, Scaled(10 * s), 50, 170, 500, 900, Shape::Chunk, pal.chip, pal.chipFade, 2.4F, 2, 180, 360, 900, 0.4F, 1);
			Spray(fx.pos, Scaled(8 * s), 15, 70, 800, 1400, Shape::Puff, pal.dust, pal.dustFade, 10 * s, 30 * s, 10, 40, 0, 0.8F, 0.4F);
		}
		if (!bone && !fx.erupted && fx.age >= fx.wait) {
			// The ground bursts: a white flash, a soft wave of cold, earth thrown up, frost flakes and a breath of mist.
			fx.erupted = true;
			AddRing(fx.pos + Vec { 0, -45 * fx.size }, 0, 28 * fx.size, 120, 0, { 235, 248, 255 }, 0.7F, true, false);
			AddRing(fx.pos, 0, TileRadius * 1.8F * fx.size, 300, 3, cold.mid, 0.6F, false, true);
			Spray(fx.pos, Scaled(10 * fx.size), 50, 160, 600, 1000, Shape::Chunk, { 70, 64, 60 }, { 35, 32, 30 }, 3, 2.5F, 160, 340, 900, 0.4F, 1);
			for (int i = 0; i < Scaled(18 * fx.size); i++)
				FrostFlake(fx.pos, Random(5, 60) * fx.size, 18 * fx.size);
			Spray(fx.pos, Scaled(2 * fx.size), 15, 40, 700, 1100, Shape::Puff, { 175, 208, 238 }, { 100, 130, 170 }, 8 * fx.size, 20 * fx.size, 10, 30, -5, 0.5F, 0.12F);
		}
		if (bone && fx.erupted && !fx.shattered && (fx.kind == SpikeKind::Pod || fx.kind == SpikeKind::Canister || fx.kind == SpikeKind::Effigy)) {
			// A pod sweats venom, a canister hisses a thin green leak and an effigy's skull breathes plague.
			const Crystal &crystal = fx.crystals.front();
			const float rate = (fx.kind == SpikeKind::Pod ? 3.F : 6.F) * Intensity();
			const float top = fx.kind == SpikeKind::Effigy ? crystal.height + 6 : crystal.height * 0.8F;
			for (int i = static_cast<int>(rate * dt + Random(0, 1)); i > 0; i--)
				Spray(fx.pos + crystal.base + Vec { Random(-0.3F, 0.3F) * crystal.width, -top }, 1, 3, 14, 900, 1500, Shape::Puff, { 128, 176, 48 }, { 58, 86, 22 }, 3, 12, 8, 24, -20, 0.6F, 0.3F);
		} else if (bone && fx.erupted && !fx.shattered) {
			// While it stands, grit trickles off the bone.
			const float rate = (fx.kind == SpikeKind::Thorn ? 1.5F : 5.F) * fx.size * Intensity();
			for (int i = static_cast<int>(rate * dt + Random(0, 1)); i > 0; i--) {
				const Crystal &crystal = fx.crystals[NextRandom() % fx.crystals.size()];
				const float up = Random(0.3F, 0.9F) * crystal.height;
				Spray(fx.pos + crystal.base + crystal.lean * up + crystal.curl * 0.5F + Vec { 0, -up }, 1, 2, 12, 600, 1000, Shape::Puff, pal.dust, pal.dustFade, 3, 9, -10, 0, 60, 0.6F, 0.25F);
			}
		}
		if (!bone && fx.erupted && !fx.shattered) {
			// While it stands, flakes of frost drift up off it like embers off a torch.
			const float rate = 26 * fx.size * Intensity();
			for (int i = static_cast<int>(rate * dt + Random(0, 1)); i > 0; i--) {
				const Crystal &crystal = fx.crystals[NextRandom() % fx.crystals.size()];
				const float up = Random(0.2F, 0.95F) * crystal.height;
				FrostFlake(fx.pos + crystal.base + Vec { crystal.lean.x * up, crystal.lean.y * up }, up, crystal.width * 0.3F);
			}
		}
		if (fx.erupted && !fx.shattered && fx.age >= fx.wait + fx.stand) {
			// Each crystal breaks into a few big pieces that topple and fall, with a crunch of splinters and frost.
			fx.shattered = true;
			for (const Crystal &crystal : fx.crystals) {
				const Vec base = fx.pos + crystal.base;
				const int pieces = crystal.height > 80 * fx.size ? 3 : (crystal.height > 30 * fx.size ? 2 : 1);
				// The big one breaks toward a side and its pieces fall that way like a felled column.
				const float fall = Random(0, 1) < 0.5F ? -1.F : 1.F;
				Vec out = crystal.base;
				const float length = Length(out);
				out = length > 1 ? out * (1 / length) : Vec { Random(-1, 1), Random(-0.5F, 0.5F) };
				for (int j = 0; j < pieces; j++) {
					const float y0 = crystal.height * j / pieces;
					const float y1 = crystal.height * (j + 1) / pieces;
					const float mid = (y0 + y1) / 2;
					const float along = mid / std::max(crystal.height, 1.F);
					IceChunk chunk;
					chunk.pos = base + Vec { crystal.lean.x * mid, crystal.lean.y * mid } + crystal.curl * (along * along);
					chunk.z = mid;
					const float high = static_cast<float>(j + 1) / pieces;
					const float speed = Random(40, 90) * (0.5F + high);
					const Vec away = length > 1 ? out : Vec { fall, Random(-0.3F, 0.3F) };
					chunk.vel = away * speed + Vec { Random(-12, 12), Random(-6, 6) };
					chunk.vz = Random(10, 50) * high;
					chunk.angle = std::atan(crystal.lean.x);
					chunk.spin = Random(3.F, 6.F) * (away.x < 0 ? -1.F : 1.F) * (0.5F + high);
					chunk.wb = CrystalWidth(crystal, y0);
					chunk.wt = CrystalWidth(crystal, y1);
					chunk.height = y1 - y0;
					chunk.life = Random(850, 1100);
					fx.chunks.push_back(chunk);
				}
				for (int i = 0; i < Scaled(crystal.height / 30); i++) {
					const float up = Random(0, 1) * crystal.height;
					if (bone)
						IceSplinter(base + crystal.lean * up, up, Random(40, 140), Random(40, 200), pal.chip, Random(3, 5), Random(300, 550), pal.chipFade);
					else
						IceSplinter(base + crystal.lean * up, up, Random(40, 140), Random(40, 200), cold.core, Random(3, 5), Random(300, 550));
				}
				if (bone) {
					// Bone crumbles to grit rather than breaking clean.
					if (crystal.height > 40 * fx.size)
						Spray(base + Vec { 0, -crystal.height * 0.4F }, Scaled(2), 10, 40, 700, 1200, Shape::Puff, pal.dust, pal.dustFade, 10, 24, 0, 30, -5, 0.5F, 0.3F);
					continue;
				}
				if (crystal.height > 70 * fx.size)
					Spray(base + Vec { 0, -crystal.height * 0.4F }, Scaled(2), 10, 40, 700, 1200, Shape::Puff, { 190, 220, 245 }, { 110, 140, 180 }, 10, 24, 0, 30, -5, 0.5F, 0.2F);
			}
			if (bone) {
				AddRing(fx.pos, 0, TileRadius * 1.3F * fx.size, 300, 8 * fx.size, { 120, 104, 82 }, 0.4F, false, true, true);
			} else {
				for (int i = 0; i < Scaled(20 * fx.size); i++)
					FrostFlake(fx.pos, Random(5, 90) * fx.size, 20 * fx.size);
				AddRing(fx.pos + Vec { 0, -40 * fx.size }, 0, 36 * fx.size, 120, 0, cold.mid, 0.55F, true, false);
			}
		}
		for (IceChunk &chunk : fx.chunks) {
			chunk.age += ms;
			chunk.pos = chunk.pos + chunk.vel * dt;
			chunk.vz -= 1300 * dt;
			chunk.z += chunk.vz * dt;
			chunk.angle += chunk.spin * dt;
			const float floor = std::min(chunk.wb, chunk.height) * 0.3F;
			if (chunk.z <= floor && chunk.vz < 0) {
				// It hits the ground: one small bounce, then it lies there and slides to a stop, shedding frost.
				chunk.z = floor;
				chunk.vz = chunk.landed ? 0 : -chunk.vz * 0.22F;
				chunk.vel = chunk.vel * (chunk.landed ? 0.85F : 0.4F);
				chunk.spin *= 0.4F;
				if (!chunk.landed && chunk.height > 12 && !bone)
					for (int i = 0; i < 3; i++)
						FrostFlake(chunk.pos, 2, chunk.wb * 0.5F);
				chunk.landed = true;
			}
		}
	}
	std::erase_if(IceSpikes, [](const IceSpikeFx &fx) { return fx.age >= fx.life; });
}

/** @brief A random spot inside poison lying on the ground. */
Vec InMiasma(const MiasmaFx &fx, float reach = 0.9F)
{
	const float angle = Random(0, 2 * Pi);
	const float d = std::sqrt(Random(0, 1)) * fx.radius * reach;
	return fx.pos + Vec { std::cos(angle) * d, std::sin(angle) * d * 0.5F };
}

void AdvanceMiasmas(float ms)
{
	const float dt = ms / 1000;
	for (MiasmaFx &fx : Miasmas) {
		fx.age += ms;
		if (fx.age >= fx.life - MiasmaFadeMs)
			continue;
		const float area = fx.radius / TileRadius * Intensity();
		switch (fx.kind) {
		case MiasmaKind::Acid:
			// Acid seethes: bubbles rise and pop in little rings, and a sour steam lifts off it.
			fx.bubbles += 9 * area * dt;
			fx.wisps += 3 * area * dt;
			for (; fx.bubbles >= 1; fx.bubbles--) {
				const Vec at = InMiasma(fx);
				Spray(at, 1, 0, 5, 250, 450, Shape::Dot, { 225, 255, 140 }, { 120, 180, 40 }, 1.4F, 3.2F, 8, 24, 0, 0.5F, 0.75F);
				if (NextRandom() % 3 == 0)
					AddRing(at, 0, 7, 320, 1.2F, { 170, 230, 70 }, 0.5F, false, true);
			}
			for (; fx.wisps >= 1; fx.wisps--)
				Spray(InMiasma(fx), 1, 2, 10, 900, 1500, Shape::Puff, { 150, 200, 70 }, { 70, 100, 30 }, 5, 16, 10, 30, -15, 0.6F, 0.22F);
			break;
		case MiasmaKind::Gas:
			// A cloud of gas rolls and swirls, thick and low.
			fx.wisps += 12 * area * dt;
			for (; fx.wisps >= 1; fx.wisps--)
				Spray(InMiasma(fx, 1.F), 1, 4, 18, 1200, 2000, Shape::Puff, { 124, 172, 46 }, { 56, 84, 22 }, 10, 28, 4, 18, -6, 0.5F, 0.3F);
			break;
		case MiasmaKind::Bog:
			// The bog belches: slow fat bubbles, a dark burp of gas, flies over it.
			fx.bubbles += 5 * area * dt;
			fx.wisps += 1.5F * area * dt;
			for (; fx.bubbles >= 1; fx.bubbles--) {
				const Vec at = InMiasma(fx);
				Spray(at, 1, 0, 3, 400, 700, Shape::Dot, { 130, 160, 70 }, { 50, 70, 24 }, 2, 4.5F, 4, 12, 0, 0.5F, 0.6F);
				AddRing(at, 0, 10, 500, 1.4F, { 90, 120, 50 }, 0.4F, false, true);
			}
			for (; fx.wisps >= 1; fx.wisps--) {
				Spray(InMiasma(fx), 1, 2, 8, 1200, 1800, Shape::Puff, { 74, 92, 40 }, { 40, 50, 22 }, 8, 22, 5, 15, -5, 0.5F, 0.3F);
				Spray(InMiasma(fx), 1, 30, 60, 500, 900, Shape::Dot, { 30, 30, 20 }, { 20, 20, 14 }, 1.4F, 1.4F, 10, 30, 0, 0.1F, 0.8F);
			}
			break;
		}
	}
	std::erase_if(Miasmas, [](const MiasmaFx &fx) { return fx.age >= fx.life; });
}

/** @brief Where something thrown is now, and how high. */
Vec LobAt(const LobFx &fx, float &z)
{
	const float f = std::clamp(fx.age / std::max(fx.life, 1.F), 0.F, 1.F);
	z = fx.height * 4 * f * (1 - f);
	return fx.from + (fx.to - fx.from) * f;
}

void AdvanceLobs(float ms)
{
	const float dt = ms / 1000;
	for (LobFx &fx : Lobs) {
		fx.age += ms;
		fx.drips += (fx.kind == LobKind::Canister ? 20.F : 30.F) * Intensity() * dt;
		float z = 0;
		const Vec at = LobAt(fx, z);
		for (; fx.drips >= 1; fx.drips--) {
			Particle p;
			p.pos = at;
			p.z = z + 6;
			if (fx.kind == LobKind::Bomb || fx.kind == LobKind::Spark) {
				// Sparks fly from the bomb's fuse, or crackle off the ball of lightning.
				const Colours spark = ColoursOf(fx.kind == LobKind::Bomb ? Element::Fire : Element::Lightning);
				p.shape = Shape::Streak;
				p.vel = { Random(-40, 40), Random(-30, 10) };
				p.gravity = fx.kind == LobKind::Bomb ? 200 : 0;
				p.drag = 2;
				p.life = Random(150, 300);
				p.size0 = 1.6F;
				p.size1 = 0.6F;
				p.c0 = spark.core;
				p.c1 = spark.edge;
			} else if (fx.kind == LobKind::Canister) {
				// A hiss of gas from its nozzle.
				p.shape = Shape::Puff;
				p.life = Random(500, 800);
				p.size0 = 3;
				p.size1 = 10;
				p.c0 = { 128, 176, 48 };
				p.c1 = { 58, 86, 22 };
				p.alpha = 0.3F;
				p.drag = 0.6F;
			} else {
				// Venom slops out of the flask or weeps from the pod and falls.
				p.vel = { Random(-10, 10), Random(-5, 5) };
				p.gravity = 300;
				p.life = Random(400, 700);
				p.size0 = 2;
				p.size1 = 1.2F;
				p.c0 = { 220, 255, 140 };
				p.c1 = { 110, 170, 30 };
			}
			AddParticle(p);
		}
	}
	std::erase_if(Lobs, [](const LobFx &fx) { return fx.age >= fx.life; });
}

float Luminance(const SDL_Color &c)
{
	return 0.3F * c.r + 0.59F * c.g + 0.11F * c.b;
}

/** @brief Flame colours: bright and warm, or white hot. */
bool IsFlameColour(const SDL_Color &c)
{
	const float lum = Luminance(c);
	if (c.r > 225 && c.g > 225 && c.b > 200)
		return true;
	return lum >= 135 && c.r >= 170 && c.r >= c.b + 60;
}

/**
 * @brief Finds the flames in a sprite frame: its bright warm pixels, grouped into blobs.
 * Works on any torch, candle or fire without knowing where its art puts the flame.
 */
const std::vector<HotSpot> &FlameSpots(ClxSprite sprite)
{
	auto [it, added] = HotSpots.try_emplace(sprite.pixelData());
	std::vector<HotSpot> &spots = it->second;
	if (!added)
		return spots;
	const int width = sprite.width();
	const int height = sprite.height();
	if (width <= 0 || height <= 0)
		return spots;
	OwnedSurface canvas(width, height);
	ClxDraw(canvas, { 0, height - 1 }, sprite);

	constexpr int Cell = 6;
	const int columns = (width + Cell - 1) / Cell;
	const int rows = (height + Cell - 1) / Cell;
	struct Bin {
		int count = 0;
		float x = 0;
		float y = 0;
		int group = -1;
	};
	std::vector<Bin> bins(static_cast<size_t>(columns * rows));
	for (int y = 0; y < height; y++) {
		const uint8_t *line = canvas.at(0, y);
		for (int x = 0; x < width; x++) {
			if (line[x] == 0 || !IsFlameColour(logical_palette[line[x]]))
				continue;
			Bin &bin = bins[static_cast<size_t>((y / Cell) * columns + x / Cell)];
			bin.count++;
			bin.x += static_cast<float>(x);
			bin.y += static_cast<float>(y);
		}
	}
	// Neighbouring cells with flame in them make one flame.
	for (int start = 0; start < columns * rows; start++) {
		if (bins[start].count < 2 || bins[start].group != -1)
			continue;
		int count = 0;
		float sumX = 0;
		float sumY = 0;
		std::vector<int> open { start };
		bins[start].group = start;
		while (!open.empty()) {
			const int at = open.back();
			open.pop_back();
			count += bins[at].count;
			sumX += bins[at].x;
			sumY += bins[at].y;
			const int cx = at % columns;
			const int cy = at / columns;
			for (int dy = -1; dy <= 1; dy++) {
				for (int dx = -1; dx <= 1; dx++) {
					const int nx = cx + dx;
					const int ny = cy + dy;
					if (nx < 0 || ny < 0 || nx >= columns || ny >= rows)
						continue;
					Bin &next = bins[static_cast<size_t>(ny * columns + nx)];
					if (next.count < 2 || next.group != -1)
						continue;
					next.group = start;
					open.push_back(ny * columns + nx);
				}
			}
		}
		if (count < 3)
			continue;
		spots.push_back({ { sumX / count, sumY / count - static_cast<float>(height - 1) }, std::sqrt(static_cast<float>(count)) });
	}
	std::sort(spots.begin(), spots.end(), [](const HotSpot &a, const HotSpot &b) { return a.size > b.size; });
	if (spots.size() > 8)
		spots.resize(8);
	return spots;
}

/** @brief A flame's brightness right now: an uneven flicker, different for each flame. */
float Flicker(Vec pos, float speed = 1)
{
	const float phase = std::fmod(pos.x * 0.137F + pos.y * 0.071F, 2 * Pi);
	const float t = AmbientTime * speed;
	return 0.84F + 0.09F * std::sin(t * 0.011F + phase) + 0.07F * std::sin(t * 0.029F + phase * 1.7F);
}

/** @brief Smooth noise in 0..1 along time, from a seed: a value per step, eased between. */
float SmoothNoise(uint32_t seed, float time)
{
	const auto value = [seed](int step) {
		uint32_t h = (static_cast<uint32_t>(step) * 2654435761U) ^ (seed * 2246822519U);
		h ^= h >> 15;
		h *= 2246822519U;
		h ^= h >> 13;
		return static_cast<float>(h & 0xFFFF) / 65535.F;
	};
	const float floor = std::floor(time);
	const float f = time - floor;
	const float ease = f * f * (3 - 2 * f);
	const int step = static_cast<int>(floor);
	return value(step) + (value(step + 1) - value(step)) * ease;
}

/**
 * @brief A real flame's brightness: a slow breathing, a quicker waver and now and then a gust that dips it, never
 * in step with another flame. Candles burn steadier than torches.
 */
float NaturalFlicker(uint32_t seed, bool candle)
{
	const float t = AmbientTime;
	const float phase = static_cast<float>(seed % 628) / 100.F;
	const float breathe = std::sin(t * 0.0013F + phase);
	const float waver = SmoothNoise(seed, t * 0.009F) - 0.5F;
	const float gust = std::max(0.F, SmoothNoise(seed ^ 0x9E3779B9U, t * 0.0016F) - 0.72F) / 0.28F;
	if (candle)
		return 0.93F + 0.03F * breathe + 0.06F * waver - 0.08F * gust;
	return 0.86F + 0.05F * breathe + 0.16F * waver - 0.2F * gust;
}

} // namespace

uint32_t FlameSeed(Point tile)
{
	// As ScanFlames seeds an object's first flame.
	const uint32_t seed = (static_cast<uint32_t>(tile.x) * 73856093U) ^ (static_cast<uint32_t>(tile.y) * 19349663U);
	return seed * 1664525U + 1013904223U;
}

float FlameFlicker(uint32_t seed, bool candle)
{
	// NaturalFlicker's average: its waver and breathing even out, and its gusts take a little off.
	return NaturalFlicker(seed, candle) / (candle ? 0.925F : 0.83F);
}

float Clock()
{
	return AmbientTime;
}

namespace {

/**
 * @brief Idea 25, flames that flutter as things pass: how much each flame object's flame flutters (1 as a hero or
 * monster hurries past within FlutterReach tiles, dying away over FlutterMs), and the way it leans, away from them, as
 * a direction on screen.
 */
struct Flutter {
	float amount = 0;
	Vec lean { 0, 0 };
};
std::array<Flutter, MAXOBJECTS> Flutters {};
bool AnyFlutter = false;
constexpr float FlutterMs = 400;
constexpr float FlutterReach = 1.8F;

} // namespace

float FlameFlutter(Point tile)
{
	if (!AnyFlutter || !InDungeonBounds(tile))
		return 0;
	const int8_t at = dObject[tile.x][tile.y];
	if (at == 0)
		return 0;
	return Flutters[static_cast<size_t>(std::abs(at) - 1)].amount;
}

namespace {

bool IsCandle(const Object &object)
{
	return IsAnyOf(object._otype, OBJ_CANDLE1, OBJ_CANDLE2, OBJ_BOOKCANDLE, OBJ_STORYCANDLE, OBJ_L5CANDLE);
}

/**
 * @brief The flames of an object's whole animation: the spots found in its frames, grouped where they sit, so the
 * glow stays put while the classic sprite flickers through its frames. A candle has one flame.
 */
const std::vector<HotSpot> &SteadyFlameSpots(const Object &object)
{
	const ClxSpriteList list = *object._oAnimData;
	const ClxSprite first = list[0];
	auto [it, added] = SteadySpots.try_emplace(first.pixelData());
	std::vector<HotSpot> &steady = it->second;
	if (!added)
		return steady;
	struct Group {
		float x = 0, y = 0, size = 0;
		int frames = 0;
	};
	std::vector<Group> groups;
	const uint32_t frames = list.numSprites();
	for (uint32_t frame = 0; frame < frames; frame++) {
		const ClxSprite sprite = list[frame];
		// Frames of other widths sit differently; keep to the first frame's.
		if (sprite.width() != first.width())
			continue;
		for (const HotSpot &spot : FlameSpots(sprite)) {
			Group *match = nullptr;
			for (Group &group : groups) {
				const float gx = group.x / static_cast<float>(group.frames);
				const float gy = group.y / static_cast<float>(group.frames);
				if (std::abs(gx - spot.offset.x) < 9 && std::abs(gy - spot.offset.y) < 9) {
					match = &group;
					break;
				}
			}
			if (match == nullptr)
				match = &groups.emplace_back();
			match->x += spot.offset.x;
			match->y += spot.offset.y;
			match->size += spot.size;
			match->frames++;
		}
	}
	for (const Group &group : groups) {
		// A flame shows in most frames; a stray bright pixel now and then isn't one.
		if (group.frames * 3 < static_cast<int>(frames))
			continue;
		const float n = static_cast<float>(group.frames);
		steady.push_back({ { group.x / n, group.y / n }, group.size / n });
	}
	std::sort(steady.begin(), steady.end(), [](const HotSpot &a, const HotSpot &b) { return a.size > b.size; });
	if (IsCandle(object) && steady.size() > 1)
		steady.resize(1);
	return steady;
}

Rank RankOf(const Monster &monster)
{
	if (monster.type().type == MT_DIABLO || (monster.isUnique() && monster.uniqueType <= UniqueMonsterType::NaKrul))
		return Rank::Boss;
	if (monster.isUnique())
		return Rank::Unique;
	switch (GetMonsterAffixes(monster).rarity) {
	case MonsterRarity::Magic: return Rank::Magic;
	case MonsterRarity::Rare: return Rank::Rare;
	default: return Rank::Normal;
	}
}

/** @brief The monster that cast a missile, if a monster did. */
const Monster *CasterOf(const Missile &missile)
{
	if (missile._micaster != TARGET_PLAYERS || missile._misource < 0 || static_cast<size_t>(missile._misource) >= MaxMonsters)
		return nullptr;
	return &Monsters[missile._misource];
}

/** @brief How big a missile's effects are: the hero's full size, monsters' and traps' a little smaller, bosses' bigger. */
float CasterScale(const Missile &missile)
{
	if (missile._micaster != TARGET_PLAYERS)
		return 1;
	const Monster *caster = CasterOf(missile);
	if (caster == nullptr)
		return 0.8F;
	return RankOf(*caster) >= Rank::Unique ? 1.3F : 0.8F;
}

TrailStyle StyleOf(MissileID id)
{
	switch (id) {
	case MissileID::BloodStar: return TrailStyle::Ribbon;
	case MissileID::Acid: return TrailStyle::Drip;
	case MissileID::MagmaBall: return TrailStyle::Magma;
	case MissileID::OrangeFlare:
	case MissileID::YellowFlare:
	case MissileID::BlueFlare:
	case MissileID::BlueFlare2:
	case MissileID::RedFlare: return TrailStyle::Orb;
	default: return TrailStyle::Plain;
	}
}

bool IsFlameObject(const Object &object)
{
	switch (object._otype) {
	case OBJ_L1LIGHT:
	case OBJ_SKFIRE:
	case OBJ_CANDLE1:
	case OBJ_CANDLE2:
	case OBJ_BOOKCANDLE:
	case OBJ_STORYCANDLE:
	case OBJ_L5CANDLE:
	case OBJ_BCROSS:
	case OBJ_TBCROSS:
	case OBJ_TORCHL:
	case OBJ_TORCHR:
	case OBJ_TORCHL2:
	case OBJ_TORCHR2:
		// Their light is on while they're near enough to see (or always, for lights placed with the map).
		return object._oVar1 != 0;
	case OBJ_FLAMEHOLE:
		// The grate only shows flames while it fires.
		return true;
	default:
		return false;
	}
}

/** @brief The world's corners of the frame just drawn, with a margin. */
struct View {
	Vec min, max;

	[[nodiscard]] bool contains(Vec pos, float margin) const
	{
		return pos.x >= min.x - margin && pos.y >= min.y - margin && pos.x <= max.x + margin && pos.y <= max.y + margin;
	}
};

/** @brief A raindrop or snowflake falling through the view. */
struct Drop {
	/** @brief Where it will land. */
	Vec pos;
	/** @brief Its height above the ground, drawn as up the screen. */
	float z;
	float vz;
	float vx;
	/** @brief Snow: where in its side-to-side drift it is. */
	float sway;
	float size;
	bool snow;
	/** @brief Rain: how near the eye it falls, 0 (far off: thin, short and faint) to 1 (close by: big, fast and soft). */
	float depth = 0;
	/** @brief Rain: its own share of brightness, so no two drops look alike. */
	float bright = 1;
	float age = 0;
};

/** @brief Where a raindrop landed: a few droplets thrown up for a moment, seen in the light there. */
struct Splash {
	Vec pos;
	float age;
	float life;
	uint32_t seed;
	Rgb colour;
	float alpha;
	/** @brief It landed on water: a ring spreads where it fell, and nothing hops up. */
	bool ring = false;
};
std::vector<Splash> Splashes;

std::vector<Drop> Drops;
/** @brief The world on screen this frame, where the weather falls. */
View WeatherView;
/** @brief The world's size on screen, for the weather's dim and lightning over all of it. */
Vec WeatherSize;

float AirStrength(atmosphere::Knob knob);

/** @brief Idea 66: how bright the soft glow in the air round a flame is here (0 when it is off), and how wide against its usual size. */
float AirGlowAlpha()
{
	const float strength = std::min(AirStrength(atmosphere::Knob::Glow), 3.F);
	return strength > 0 ? strength * atmosphere::Value("glow_alpha", 0.F) : 0.F;
}

float AirGlowReach()
{
	return atmosphere::Value("glow_size", 1.F);
}

/** @brief Idea 66: a flame's soft glow in the air (Ring::haze); radius in game pixels. */
void AddAirGlow(Vec pos, float radius, Rgb colour, float alpha)
{
	if (alpha < 0.004F)
		return;
	Ring glow;
	glow.pos = pos;
	glow.r0 = glow.r1 = radius;
	glow.life = 1;
	glow.width = 0;
	glow.colour = colour;
	glow.alpha = alpha;
	glow.disc = true;
	glow.ground = false;
	glow.haze = true;
	FrameGlows.push_back(glow);
}

/** @brief POE2 Mashup: the big fires round a stake (burncros), in the burning cross rooms and set levels. */
bool IsBonfire(const Object &object)
{
	return IsAnyOf(object._otype, OBJ_BCROSS, OBJ_TBCROSS);
}

/**
 * @brief POE2 Mashup: a stake's fire as one bonfire rather than a torch's glow on every lick of its flames: a big warm
 * glow low in the fire with a hot heart, firelight on the floor round it, and a column of slow embers and soft smoke.
 * It breathes slowly, as a big fire does, without a torch's flutter (Curtis 2026-10-29).
 */
void AddBonfire(const Object &object, int16_t id, Vec corner, const std::vector<HotSpot> &spots, uint32_t seed)
{
	// Where the flames sit across the whole animation: their middle, foot, top and width.
	float area = 0;
	float sumX = 0;
	float bottom = spots.front().offset.y;
	float top = bottom;
	float left = spots.front().offset.x;
	float right = left;
	for (const HotSpot &spot : spots) {
		const float weight = spot.size * spot.size;
		area += weight;
		sumX += spot.offset.x * weight;
		bottom = std::max(bottom, spot.offset.y + spot.size * 0.5F);
		top = std::min(top, spot.offset.y - spot.size * 0.5F);
		left = std::min(left, spot.offset.x - spot.size * 0.5F);
		right = std::max(right, spot.offset.x + spot.size * 0.5F);
	}
	if (area <= 0)
		return;
	const Vec base = corner + Vec { sumX / area, bottom };
	const float height = std::clamp(bottom - top, 24.F, 140.F);
	const float halfWidth = std::clamp((right - left) * 0.5F, 10.F, 45.F);
	const float phase = static_cast<float>(seed % 628) / 100.F;
	const float breathe = 0.92F + 0.05F * std::sin(AmbientTime * 0.0011F + phase) + 0.07F * (SmoothNoise(seed, AmbientTime * 0.0035F) - 0.5F);

	Ring glow;
	glow.life = 1;
	glow.width = 0;
	glow.disc = true;
	glow.ground = false;
	glow.flame = id;
	glow.pos = base - Vec { 0, height * 0.3F };
	glow.r0 = glow.r1 = std::clamp((0.55F * height) + (0.8F * halfWidth), 40.F, 90.F) * (0.97F + 0.03F * breathe);
	glow.colour = { 255, 125, 40 };
	glow.alpha = 0.32F * breathe;
	FrameGlows.push_back(glow);
	AddAirGlow(glow.pos, glow.r1 * 1.7F * AirGlowReach(), { 255, 140, 60 }, AirGlowAlpha() * breathe);
	glow.pos = base - Vec { 0, height * 0.15F };
	glow.r0 = glow.r1 = std::clamp(0.4F * halfWidth + 0.12F * height, 10.F, 26.F);
	glow.colour = { 255, 205, 130 };
	glow.alpha = 0.45F * breathe;
	FrameGlows.push_back(glow);
	// The firelight lies on the floor, so it stays under whoever stands by the fire.
	glow.pos = TileCentre(object.position);
	glow.ground = true;
	glow.flame = -1;
	glow.r0 = glow.r1 = TileRadius * 2.2F;
	glow.colour = { 255, 140, 50 };
	glow.alpha = 0.16F * breathe;
	FrameGlows.push_back(glow);

	Emitter emitter { base, std::sqrt(area), Ambient::Bonfire, { 255, 150, 50 }, halfWidth, id };
	emitter.height = height;
	Emitters.push_back(emitter);
}

/** @brief A beam of the burning cross in its sprite (burncros), in pixels from the sprite's top left. */
struct CrossBeam {
	Point from;
	Point to;
};

/** @brief The size of the burning cross's sprite, the same in all its frames; the beams below are measured off it. */
constexpr int CrossSpriteSize = 160;
/**
 * @brief The cross's wood in the sprite, a dark shape in its blaze: the upright stands at x 78 from the ground (y 135) up
 * to its top (y 80), and the bar crosses it low, running down the isometric slope from (62, 114) to (98, 131).
 */
constexpr std::array<CrossBeam, 2> CrossBeams { { { { 78, 135 }, { 78, 80 } }, { { 62, 114 }, { 98, 131 } } } };
/** @brief How far apart the flames sit along the wood, in sprite pixels. */
constexpr int CrossFlameSpacing = 6;

/**
 * @brief POE2 Mashup: small flames along the burning cross's upright and bar, hugging its shape (Curtis, Rogue run 2: the
 * one big bonfire glow "looks like you threw a special effect on top of it without blending it at all"). Each flame
 * flickers on its own with a small warm light; one soft glow ties them into the sprite's own blaze, and the firelight
 * lies on the floor round it.
 */
void AddBurningCross(const Object &object, int16_t id, Vec corner, int spriteHeight, uint32_t seed)
{
	const Vec topLeft = corner - Vec { 0, static_cast<float>(spriteHeight - 1) };
	const std::vector<Point> &flames = BurningCrossFlames();
	for (size_t i = 0; i < flames.size(); i++) {
		const uint32_t flameSeed = (seed + static_cast<uint32_t>(i) * 40503U) * 2654435761U;
		const Vec at = topLeft + Vec { static_cast<float>(flames[i].x), static_cast<float>(flames[i].y) };
		const float flicker = NaturalFlicker(flameSeed, false);
		// The flames up the wood burn a little smaller than those at its foot and on the bar.
		const float size = flames[i].y < 100 ? 0.8F : 1.F;
		Ring glow;
		glow.pos = at - Vec { 0, 3 };
		glow.life = 1;
		glow.width = 0;
		glow.disc = true;
		glow.ground = false;
		glow.flame = id;
		glow.r0 = glow.r1 = 10 * size * (0.94F + 0.06F * flicker);
		glow.colour = { 255, 130, 45 };
		glow.alpha = 0.15F * flicker;
		FrameGlows.push_back(glow);
		glow.r0 = glow.r1 = 3.5F * size;
		glow.colour = { 255, 205, 130 };
		glow.alpha = 0.3F * flicker;
		FrameGlows.push_back(glow);
		Emitters.push_back({ at, size, Ambient::CrossFlame, { 255, 150, 50 }, 0, id });
	}
	const float phase = static_cast<float>(seed % 628) / 100.F;
	const float breathe = 0.92F + 0.05F * std::sin(AmbientTime * 0.0011F + phase) + 0.07F * (SmoothNoise(seed, AmbientTime * 0.0035F) - 0.5F);
	Ring glow;
	glow.life = 1;
	glow.width = 0;
	glow.disc = true;
	glow.ground = false;
	glow.flame = id;
	glow.pos = topLeft + Vec { 80, 110 };
	glow.r0 = glow.r1 = 44 * (0.97F + 0.03F * breathe);
	glow.colour = { 255, 125, 40 };
	glow.alpha = 0.16F * breathe;
	FrameGlows.push_back(glow);
	AddAirGlow(glow.pos, 78 * AirGlowReach(), { 255, 140, 60 }, AirGlowAlpha() * breathe);
	glow.pos = TileCentre(object.position);
	glow.ground = true;
	glow.flame = -1;
	glow.r0 = glow.r1 = TileRadius * 2.F;
	glow.colour = { 255, 140, 50 };
	glow.alpha = 0.14F * breathe;
	FrameGlows.push_back(glow);
}

void ScanFlames(const View &view)
{
	const float airGlow = AirGlowAlpha();
	const float airReach = AirGlowReach();
	for (int i = 0; i < ActiveObjectCount; i++) {
		const int id = ActiveObjects[i];
		const Object &object = Objects[id];
		if (!IsFlameObject(object) || !object._oAnimData || object._oAnimFrame == 0)
			continue;
		const ClxSprite sprite = ObjectSprite(object);
		const Displacement offset = object.getRenderingOffset(sprite, object.position);
		const Vec corner = TileCentre(object.position) + Vec { static_cast<float>(offset.deltaX - 32), static_cast<float>(offset.deltaY + 16) };
		if (!view.contains(corner, 200))
			continue;
		const bool candle = IsCandle(object);
		uint32_t seed = (static_cast<uint32_t>(object.position.x) * 73856093U) ^ (static_cast<uint32_t>(object.position.y) * 19349663U);
		// The grate's fire comes and goes with its frames; the lights keep their flames where the whole animation has them.
		const std::vector<HotSpot> &spots = object._otype == OBJ_FLAMEHOLE ? FlameSpots(sprite) : SteadyFlameSpots(object);
		if (IsBonfire(object)) {
			if (sprite.width() == CrossSpriteSize && sprite.height() == CrossSpriteSize)
				AddBurningCross(object, static_cast<int16_t>(id), corner, sprite.height(), seed);
			else if (!spots.empty())
				AddBonfire(object, static_cast<int16_t>(id), corner, spots, seed);
			continue;
		}
		for (const HotSpot &spot : spots) {
			seed = seed * 1664525U + 1013904223U;
			Vec pos = corner + spot.offset;
			// A candle's flame sways a little.
			if (candle)
				pos.x += 0.6F * std::sin(AmbientTime * 0.0021F + static_cast<float>(seed % 628) / 100.F);
			float flicker = NaturalFlicker(seed, candle);
			// As someone hurries past, it leans away from them and shivers (idea 25).
			if (const Flutter &flutter = Flutters[static_cast<size_t>(id)]; flutter.amount > 0) {
				const float shiver = std::sin(AmbientTime * 0.047F + static_cast<float>(seed % 628) / 100.F);
				pos = pos + flutter.lean * (2.2F * flutter.amount) + Vec { 0.8F * flutter.amount * shiver, 0 };
				flicker *= 1 + flutter.amount * (0.14F * shiver - 0.1F);
			}
			const float s = spot.size;
			Ring glow;
			glow.pos = pos;
			glow.life = 1;
			glow.width = 0;
			glow.disc = true;
			glow.ground = false;
			glow.flame = static_cast<int16_t>(id);
			// A wide warm halo, then a hot core.
			glow.r0 = glow.r1 = (8 + 3.F * s) * (0.95F + 0.05F * flicker);
			glow.colour = { 255, 130, 45 };
			glow.alpha = std::min(0.34F, 0.1F + 0.025F * s) * flicker;
			FrameGlows.push_back(glow);
			glow.r0 = glow.r1 = 2 + 0.9F * s;
			glow.colour = { 255, 210, 140 };
			glow.alpha = 0.4F * flicker;
			FrameGlows.push_back(glow);
			// Idea 66: the flame's light spread wide and faint in the air round it, a little more for a bigger flame.
			AddAirGlow(pos, (26 + 7 * s) * airReach, { 255, 150, 70 }, airGlow * std::min(1.F, 0.55F + 0.12F * s) * flicker);
			Emitters.push_back({ pos, s, Ambient::Flame, { 255, 150, 50 }, 0, static_cast<int16_t>(id) });
		}
	}
}

/** @brief The element a monster's spells look like, or nullopt for monsters that don't cast. */
std::optional<Element> CastingElement(const Monster &monster)
{
	switch (monster.ai) {
	case MonsterAIID::Counselor:
	case MonsterAIID::Lich:
	case MonsterAIID::ArchLich:
	case MonsterAIID::Psychorb:
		return Element::Arcane;
	case MonsterAIID::Succubus:
	case MonsterAIID::LazarusSuccubus:
	case MonsterAIID::Necromorb:
		return Element::Blood;
	case MonsterAIID::Storm:
		return Element::Lightning;
	case MonsterAIID::Magma:
	case MonsterAIID::Mega:
	case MonsterAIID::FireBat:
	case MonsterAIID::Torchant:
	case MonsterAIID::Diablo:
		return Element::Fire;
	case MonsterAIID::Acid:
	case MonsterAIID::AcidUnique:
	case MonsterAIID::BoneDemon:
		return Element::Chaos;
	case MonsterAIID::Lazarus:
		return Element::Holy;
	default:
		return std::nullopt;
	}
}

/** @brief The moment a monster changes what it's doing: casting, fading, charging, healing or dying. */
void OnModeChange(const Monster &monster, MonsterMode from, MonsterMode to, Vec feet, Rank rank)
{
	const float big = rank >= Rank::Unique ? 1.5F : 1.F;
	if (IsAnyOf(to, MonsterMode::RangedAttack, MonsterMode::SpecialRangedAttack, MonsterMode::FadeIn, MonsterMode::FadeOut, MonsterMode::Heal) || (to == MonsterMode::Death && rank != Rank::Normal))
		TelemetryEffect("monster", StrCat(monster.name(), " ", magic_enum::enum_name(to)), monster.position.tile.x, monster.position.tile.y);
	switch (to) {
	case MonsterMode::RangedAttack:
	case MonsterMode::SpecialRangedAttack:
		if (const std::optional<Element> element = CastingElement(monster)) {
			SigilFx sigil;
			sigil.pos = feet;
			sigil.radius = TileRadius * 0.7F * big;
			sigil.life = 650;
			sigil.colours = ColoursOf(*element);
			sigil.seed = NextRandom() | 1;
			sigil.glyphs = 6;
			sigil.star = 5;
			Sigils.push_back(sigil);
		}
		break;
	case MonsterMode::FadeIn:
	case MonsterMode::FadeOut: {
		// Shadows boiling off as it slips in or out of sight.
		Spray(feet + Vec { 0, -24 }, Scaled(10 * big), 20, 70, 500, 900, Shape::Puff, { 30, 20, 40 }, { 10, 8, 14 }, 8, 22, 10, 40, 0, 0.8F, 0.45F);
		Spray(feet + Vec { 0, -24 }, Scaled(10 * big), 30, 110, 300, 600, Shape::Dot, { 190, 150, 255 }, { 60, 30, 120 }, 2, 0.4F, 20, 90, 0, 1.5F, 0.8F);
		break;
	}
	case MonsterMode::Heal:
		HolyImpact(feet, 0.6F * big, { { 220, 255, 220 }, { 90, 230, 110 }, { 30, 120, 50 } });
		break;
	case MonsterMode::Death:
		// A few drops of blood fly off the body, bounce and settle (more off a rare, more again off a unique or boss); the
		// undead shed chips of bone instead.
		ThrowGore(feet, &monster, rank >= Rank::Unique ? 1.4F : 1.F, DebrisCount(rank >= Rank::Unique ? 8 : (rank == Rank::Rare ? 6 : 4)));
		switch (rank) {
		case Rank::Normal:
			break;
		case Rank::Magic:
			HolyImpact(feet, 0.6F, ColoursOf(Element::Arcane));
			break;
		case Rank::Rare:
			HolyImpact(feet, 1.1F, { { 255, 245, 210 }, { 255, 200, 80 }, { 190, 120, 20 } });
			AddRing(feet, 0, TileRadius * 2, 450, 3, { 255, 200, 80 }, 0.8F, false, true);
			break;
		case Rank::Unique:
		case Rank::Boss: {
			// The soul tears loose: a pillar of light, a shockwave and the floor cracking.
			const Colours c { { 255, 240, 220 }, { 255, 120, 40 }, { 150, 20, 10 } };
			AddBolt(feet + Vec { 0, -340 }, feet, 400, 7, c);
			ImpactAt(feet, Element::Fire, rank == Rank::Boss ? 2.2F : 1.5F);
			AddRing(feet, 0, TileRadius * (rank == Rank::Boss ? 5.F : 3.F), 700, 5, c.mid, 1.F, false, true);
			AddCracks(feet, TileRadius * (rank == Rank::Boss ? 2.5F : 1.6F), 7, c.mid, 4000);
			ShakeCamera(rank == Rank::Boss ? ShakeStrength::Heavy : ShakeStrength::Medium, rank == Rank::Boss ? 12 : 6);
			break;
		}
		}
		break;
	default:
		break;
	}
	if (from == MonsterMode::Charge && to != MonsterMode::Death) {
		// Slamming to a stop.
		AddRing(feet, 0, TileRadius * 1.2F * big, 300, 10, { 110, 95, 75 }, 0.45F, false, true, true);
		Spray(feet, Scaled(12 * big), 30, 110, 600, 1100, Shape::Puff, { 115, 100, 80 }, { 70, 60, 50 }, 8, 24, 10, 40, 0, 0.8F, 0.35F);
		AddCracks(feet, TileRadius * 0.8F * big, 4, { 255, 140, 50 }, 2000);
	}
}

/**
 * @brief Whether a wall stands between the tile and the camera. The effects layer is drawn over the world, so effects
 * on a monster behind a wall would shine through it (Curtis 2026-10-16); they are left out instead.
 */
bool BehindWall(Point tile)
{
	const auto solid = [](Point p) { return InDungeonBounds(p) && IsTileSolid(p); };
	return solid(tile + Displacement { 1, 1 }) || (solid(tile + Displacement { 1, 0 }) && solid(tile + Displacement { 0, 1 }));
}

/**
 * @brief Puts a marker over each towner in town who has quest news, and over each monster in the dungeon who will talk
 * (Gharbad, Zhar, Lachdanan, Snotspill), with a few motes rising off it.
 */
/** @brief A strongbox not opened yet: a slow gold glow on the floor under it and gold sparks rising off it. */
void ScanStrongboxes(const View &view)
{
	for (int i = 0; i < ActiveObjectCount; i++) {
		const Object &object = Objects[ActiveObjects[i]];
		if (!StrongboxStandsOut(object) || BehindWall(object.position))
			continue;
		const Vec feet = TileCentre(object.position);
		if (!view.contains(feet, 120))
			continue;
		const float pulse = 0.5F + 0.5F * std::sin(AmbientTime * 0.0025F + static_cast<float>(object.position.x));
		Ring glow;
		glow.pos = feet;
		glow.life = 1;
		glow.width = 0;
		glow.disc = true;
		glow.ground = true;
		glow.r0 = glow.r1 = 30 + 4 * pulse;
		glow.colour = { 255, 180, 60 };
		glow.alpha = 0.16F + 0.1F * pulse;
		FrameGlows.push_back(glow);
		glow.r0 = glow.r1 = 14;
		glow.colour = { 255, 225, 150 };
		glow.alpha = 0.18F + 0.08F * pulse;
		FrameGlows.push_back(glow);
		Emitters.push_back({ feet - Vec { 0, 12 }, 3, Ambient::Motes, { 255, 190, 70 }, 16 });
	}
}

/**
 * @brief The loot filter's beams over good items on the ground in sight (Curtis 2026-11-05), NeverSink's colours. A
 * "Temp" beam shows only for a few seconds after its item is first seen, fading out at the end.
 */
void ScanLoot(const View &view)
{
	for (int i = 0; i < ActiveItemCount; i++) {
		const Item &item = Items[ActiveItems[i]];
		const Point tile = item.position;
		// Only in sight: nothing lights up in the dark or behind a wall (Curtis 2026-11-05).
		if (item.isEmpty() || !InDungeonBounds(tile) || !HasAnyOf(dFlags[tile.x][tile.y], DungeonFlag::Visible) || BehindWall(tile))
			continue;
		const Vec feet = TileCentre(tile);
		if (!view.contains(feet, 300))
			continue;
		const uint32_t key = item._iSeed;
		const auto seen = LootSeenAt.try_emplace(key, AmbientTime).first;
		const float since = AmbientTime - seen->second;
		const std::optional<LootRgb> colour = LootBeamColour(item, since);
		if (!colour)
			continue;
		const LootStyle *style = LootFilterStyle(item);
		float alpha = std::clamp(since / 250.F, 0.F, 1.F);
		if (style != nullptr && style->beamTemp)
			alpha *= std::clamp((LootTempBeamMs - since) / 800.F, 0.F, 1.F);
		LootBeams.push_back({ feet, { colour->r, colour->g, colour->b }, alpha, static_cast<float>(key % 997) });
	}
}

/**
 * @brief How tall a figure stands in its picture: from the foot of the frame to the highest pixel drawn. Frames are cut
 * with different room over the head, so the frame's own height can't place a marker over it (Curtis 2026-11-14: the
 * marker sat on Lester's head).
 */
int DrawnHeight(ClxSprite sprite)
{
	const int width = sprite.width();
	const int height = sprite.height();
	if (width <= 0 || height <= 0)
		return 0;
	int top = height;
	// Drawn over two grounds, so a pixel counts whatever its own colour is.
	for (const uint8_t ground : { uint8_t { 0 }, uint8_t { 255 } }) {
		SDLSurfaceUniquePtr surface = SDLWrap::CreateRGBSurfaceWithFormat(0, width, height, 8, SDL_PIXELFORMAT_INDEX8);
		std::memset(surface->pixels, ground, static_cast<size_t>(surface->pitch) * height);
		ClxDraw(Surface(surface.get()), { 0, height - 1 }, sprite);
		for (int y = 0; y < top; y++) {
			const uint8_t *row = static_cast<const uint8_t *>(surface->pixels) + static_cast<ptrdiff_t>(y) * surface->pitch;
			if (std::any_of(row, row + width, [ground](uint8_t pixel) { return pixel != ground; })) {
				top = y;
				break;
			}
		}
	}
	return height - top;
}

/** @brief From the top of a towner's head (measured from the tile's middle, where the feet are counted) up to the middle of the quest mark, in world pixels. */
constexpr float QuestMarkOverHead = 22;

/** @brief How tall each kind of towner stands (DrawnHeight of the picture it was first seen in), measured once. */
float TownerTall(const Towner &towner)
{
	static std::unordered_map<int, float> tall;
	const auto [it, inserted] = tall.try_emplace(static_cast<int>(towner._ttype));
	if (inserted) {
		it->second = static_cast<float>(DrawnHeight(towner.currentSprite()));
	}
	return it->second;
}

void ScanTowners(const View &view)
{
	if (MyPlayer == nullptr) {
		QuestMarkSince.clear();
		return;
	}
	std::unordered_map<int, float> since;
	const auto mark = [&](Vec feet, float rise, int key, bool reward) {
		const float phase = static_cast<float>(key * 37 % 97);
		const Vec pos = feet - Vec { 0, rise + 3 * std::sin(AmbientTime * 0.003F + phase) };
		const auto seen = QuestMarkSince.find(key);
		const float first = seen != QuestMarkSince.end() ? seen->second : AmbientTime;
		since[key] = first;
		const float age = AmbientTime - first;
		QuestMarks.push_back({ pos, reward, phase, age });
		if (age > 500)
			Emitters.push_back({ pos - Vec { 0, 40 }, 8, Ambient::Flame, {}, 0 });
	};
	if (leveltype == DTYPE_TOWN) {
		for (const Towner &towner : Towners) {
			const QuestMarker marker = TownerQuestMarker(*MyPlayer, towner);
			if (marker == QuestMarker::None || !towner.anim)
				continue;
			const Vec feet = TileCentre(towner.position);
			if (!view.contains(feet, 150))
				continue;
			const bool reward = marker == QuestMarker::Reward;
			// Its foot (the dot of the mark) clears the top of the head by the same gap for everyone.
			mark(feet, std::min(TownerTall(towner), 130.F) + QuestMarkOverHead, static_cast<int>(towner._ttype) * 2 + (reward ? 1 : 0), reward);
		}
	} else {
		for (size_t i = 0; i < ActiveMonsterCount; i++) {
			const Monster &monster = Monsters[ActiveMonsters[i]];
			const Point tile = monster.position.tile;
			if (!CanTalkToMonst(monster) || IsBoundDemon(monster) || !monster.animInfo.sprites || !InDungeonBounds(tile) || !IsTileLit(tile) || BehindWall(tile))
				continue;
			const Vec feet = TileCentre(tile);
			if (!view.contains(feet, 150))
				continue;
			mark(feet, std::min(static_cast<float>(monster.animInfo.currentSprite().height()), 110.F) * 0.8F + 24, 1000 + static_cast<int>(ActiveMonsters[i]), false);
		}
	}
	QuestMarkSince = std::move(since);
}

void ScanMonsters(const View &view)
{
	for (size_t i = 0; i < ActiveMonsterCount; i++) {
		const Monster &monster = Monsters[ActiveMonsters[i]];
		const MonsterMode mode = monster.mode;
		auto [last, added] = LastModes.try_emplace(&monster, mode);
		const MonsterMode was = last->second;
		last->second = mode;
		if (monster.isPlayerMinion() || (monster.flags & MFLAG_HIDDEN) != 0 || !monster.animInfo.sprites)
			continue;
		const Point tile = monster.position.tile;
		if (!InDungeonBounds(tile) || !IsTileLit(tile))
			continue;
		Vec feet = TileCentre(tile);
		if (monster.isWalking()) {
			const Displacement walk = GetOffsetForWalking(monster.animInfo, monster.direction);
			feet = feet + Vec { static_cast<float>(walk.deltaX), static_cast<float>(walk.deltaY) };
		}
		if (!view.contains(feet, 150))
			continue;
		const Rank rank = RankOf(monster);
		if (!added && was != mode)
			OnModeChange(monster, was, mode, feet, rank);
		if (mode == MonsterMode::Death || BehindWall(tile))
			continue;
		const float height = std::min(static_cast<float>(monster.animInfo.currentSprite().height()), 128.F);
		const Vec body = feet - Vec { 0, height * 0.35F };

		if (mode == MonsterMode::Charge)
			Emitters.push_back({ feet, 1, Ambient::Charge, { 115, 100, 80 } });

		// Rank shows as a thin outline in its colour, drawn with the monster (see DrawMonsterRankOutline), not here:
		// rings and glows under them were too much (Curtis 2026-10-16). Only a few of a rare's modifiers show.
		if (rank == Rank::Rare) {
			const MonsterAffixes affixes = GetMonsterAffixes(monster);
			{
				if (affixes.has(MonsterMod::Regenerating))
					Emitters.push_back({ body, 5, Ambient::Motes, { 90, 235, 110 }, 14 });
				if (affixes.has(MonsterMod::ExtraLife))
					Emitters.push_back({ body, 4, Ambient::Motes, { 235, 40, 50 }, 14 });
				if (affixes.has(MonsterMod::HardHitting))
					Emitters.push_back({ body, 1, Ambient::Embers, { 255, 160, 60 } });
			}
		}

		// What the hero did to it.
		const Poe2MonsterState &state = monster.poe2;
		{
			const uint8_t status = (state.igniteTicks > 0 ? 1 : 0) | (state.shockTicks > 0 || state.electrocuteTicks > 0 ? 2 : 0) | (state.freezeTicks > 0 ? 4 : 0) | (state.chillTicks > 0 ? 8 : 0);
			uint8_t &was = LastStatus[&monster];
			if (status != was) {
				static constexpr std::array<std::string_view, 4> Names { "burning", "shocked", "frozen", "chilled" };
				for (size_t bit = 0; bit < Names.size(); bit++) {
					const bool now = (status & (1 << bit)) != 0;
					if (now != ((was & (1 << bit)) != 0))
						TelemetryEffect("status", StrCat(monster.name(), " ", Names[bit], now ? " starts" : " ends"), tile.x, tile.y);
				}
				was = status;
			}
		}
		Ring glow;
		glow.pos = body;
		glow.life = 1;
		glow.width = 0;
		glow.disc = true;
		glow.ground = false;
		if (state.igniteTicks > 0) {
			Emitters.push_back({ body, height, Ambient::Ignite, { 255, 140, 40 } });
			glow.r0 = glow.r1 = 20 + height * 0.1F;
			glow.colour = { 255, 110, 30 };
			glow.alpha = 0.15F * Flicker(body, 2);
			FrameGlows.push_back(glow);
		}
		if (state.shockTicks > 0 || state.electrocuteTicks > 0) {
			Emitters.push_back({ body, height, Ambient::Shock, { 170, 200, 255 } });
			glow.r0 = glow.r1 = 24;
			glow.colour = { 140, 170, 255 };
			glow.alpha = 0.18F + 0.1F * std::sin(AmbientTime * 0.05F);
			FrameGlows.push_back(glow);
		}
		if (state.freezeTicks > 0) {
			// Locked in ice.
			glow.r0 = glow.r1 = 18 + height * 0.25F;
			glow.colour = { 160, 225, 255 };
			glow.alpha = 0.4F;
			FrameGlows.push_back(glow);
			glow.r0 = glow.r1 = 8 + height * 0.1F;
			glow.colour = { 235, 250, 255 };
			glow.alpha = 0.35F;
			FrameGlows.push_back(glow);
		} else if (state.chillTicks > 0) {
			Emitters.push_back({ body, height, Ambient::Chill, { 180, 225, 255 } });
		}
		if (state.heavyStunTicks > 0) {
			// Stars circling its head.
			for (int star = 0; star < 3; star++) {
				const float angle = AmbientTime * 0.006F + star * 2 * Pi / 3;
				glow.pos = feet - Vec { 0, height * 0.85F } + Vec { std::cos(angle) * 16, std::sin(angle) * 8 };
				glow.r0 = glow.r1 = 4;
				glow.colour = { 255, 235, 140 };
				glow.alpha = 0.9F;
				FrameGlows.push_back(glow);
			}
		}
	}
}

/** @brief Lava (1) or water (2) for each palette-animated colour; 0 for neither. */
std::array<uint8_t, 32> FluidColours(int last)
{
	// The Poisoned Water Supply holds no lava, but its foul water is a murky yellow (red just over green, no blue) that
	// the test below takes for lava, so it got a molten glow and embers (Curtis 2026-10-21: "Tainted water has odd
	// colouring").
	const bool noLava = IsPoisonedWaterLevel();
	std::array<uint8_t, 32> kinds {};
	for (int i = 1; i <= last; i++) {
		const SDL_Color &c = logical_palette[i];
		if (c.r >= c.b + 40 && c.r >= c.g)
			kinds[i] = noLava ? 2 : 1;
		else if (c.b > c.r || c.g > c.r)
			kinds[i] = 2;
	}
	return kinds;
}

void ScanFluids(const Surface &world, const View &view)
{
	int last;
	switch (leveltype) {
	case DTYPE_CAVES:
	case DTYPE_CRYPT:
		last = 31;
		break;
	case DTYPE_NEST:
		last = 15;
		break;
	default:
		// Elsewhere the low colours don't move: they're walls and floors, not lava or water.
		return;
	}
	const std::array<uint8_t, 32> kinds = FluidColours(last);
	const bool foulWater = IsPoisonedWaterFoul();
	// The samples and patches are fixed to the dungeon, not the screen, so a patch's glow doesn't flicker as the camera
	// moves over it (Curtis 2026-10-18: "it flashes weird on cells").
	constexpr int Step = 8;
	constexpr int Cell = 48;
	const auto floorDiv = [](int value, int by) { return value >= 0 ? value / by : -((-value + by - 1) / by); };
	const int scale = CameraScale > 1.5F ? 2 : 1;
	const int width = world.w();
	const int height = world.h();
	const int originX = static_cast<int>(std::floor(CameraOrigin.x));
	const int originY = static_cast<int>(std::floor(CameraOrigin.y));
	const int worldWidth = width / scale;
	const int worldHeight = height / scale;
	const int firstColumn = floorDiv(originX, Cell);
	const int firstRow = floorDiv(originY, Cell);
	const int columns = floorDiv(originX + worldWidth - 1, Cell) - firstColumn + 1;
	const int rows = floorDiv(originY + worldHeight - 1, Cell) - firstRow + 1;
	struct Patch {
		int samples = 0;
		int lava = 0;
		int water = 0;
		float light = 0;
		float r = 0, g = 0, b = 0;
	};
	std::vector<Patch> patches(static_cast<size_t>(columns * rows));
	const int firstY = (floorDiv(originY, Step) * Step) + (Step / 2);
	const int firstX = (floorDiv(originX, Step) * Step) + (Step / 2);
	for (int wy = firstY; wy < originY + worldHeight; wy += Step) {
		const int y = (wy - originY) * scale;
		if (y < 0 || y >= height)
			continue;
		const uint8_t *line = world.at(0, y);
		Patch *rowPatches = &patches[static_cast<size_t>((floorDiv(wy, Cell) - firstRow) * columns)];
		for (int wx = firstX; wx < originX + worldWidth; wx += Step) {
			const int x = (wx - originX) * scale;
			if (x < 0 || x >= width)
				continue;
			Patch &patch = rowPatches[floorDiv(wx, Cell) - firstColumn];
			patch.samples++;
			const uint8_t index = line[x];
			if (index == 0 || index > last || kinds[index] == 0)
				continue;
			const SDL_Color &c = logical_palette[index];
			(kinds[index] == 1 ? patch.lava : patch.water)++;
			patch.light += Luminance(c) / 255.F;
			patch.r += c.r;
			patch.g += c.g;
			patch.b += c.b;
		}
	}
	const float spread = Cell / 2.F;
	// Fewer, bigger patches than before keep a screen full of lava cheap to draw; their emitters make up the rate.
	constexpr float EmitterRate = 1.5F;
	const float pulseTime = AmbientTime * 0.0016F;
	for (int row = 0; row < rows; row++) {
		for (int column = 0; column < columns; column++) {
			const Patch &patch = patches[static_cast<size_t>(row * columns + column)];
			const int total = patch.lava + patch.water;
			if (total == 0)
				continue;
			const int worldColumn = firstColumn + column;
			const int worldRow = firstRow + row;
			const Vec pos { (static_cast<float>(worldColumn) + 0.5F) * Cell, (static_cast<float>(worldRow) + 0.5F) * Cell };
			if (!view.contains(pos, Cell))
				continue;
			// Of the samples on screen, so a patch half off the edge doesn't dim.
			const float share = static_cast<float>(total) / static_cast<float>(patch.samples);
			const float light = patch.light / total;
			const Rgb average { static_cast<uint8_t>(patch.r / total), static_cast<uint8_t>(patch.g / total), static_cast<uint8_t>(patch.b / total) };
			if (patch.lava >= patch.water) {
				// Molten glow that slowly breathes, spilling a little past the lava's edge. It lies on the floor, so
				// skills, monsters and the hero over the lava are drawn on top of it, not under it.
				const float pulse = 0.85F + 0.15F * std::sin(pulseTime + worldColumn * 0.9F + worldRow * 1.3F);
				Ring glow;
				glow.pos = pos;
				glow.life = 1;
				glow.width = 0;
				glow.disc = true;
				glow.ground = true;
				glow.r0 = glow.r1 = Cell * 1.05F;
				glow.colour = { 255, 90, 20 };
				glow.alpha = 0.3F * share * (0.35F + light) * pulse;
				FrameGlows.push_back(glow);
				Emitters.push_back({ pos, share * EmitterRate, Ambient::Lava, average, spread });
			} else if (foulWater) {
				// The foul pool keeps its own colour, leaning a little green, with no clean blue-white sheen over it.
				Emitters.push_back({ pos, share * EmitterRate, Ambient::FoulWater, Mix(average, { 170, 200, 70 }, 0.35F), spread });
			} else {
				Emitters.push_back({ pos, share * EmitterRate, Ambient::Water, Mix(average, { 235, 245, 255 }, 0.55F), spread });
			}
		}
	}
}

/** @brief Somewhere random in a lava or water patch. */
Vec InPatch(const Emitter &emitter)
{
	return emitter.pos + Vec { Random(-emitter.spread, emitter.spread), Random(-emitter.spread, emitter.spread) };
}

/** @brief Turns a rate per second into how many to make this time (randomly rounded). */
int Occurrences(float perSecond, float ms)
{
	const float expected = perSecond * Intensity() * ms / 1000.F;
	int count = static_cast<int>(expected);
	if (Random(0, 1) < expected - static_cast<float>(count))
		count++;
	return count;
}

void EmitAmbient(float ms)
{
	for (const Emitter &emitter : Emitters) {
		switch (emitter.kind) {
		case Ambient::Flame: {
			const float s = emitter.size;
			for (int i = Occurrences(0.06F * s * s, ms); i > 0; i--) {
				Particle p;
				p.pos = emitter.pos + Vec { Random(-0.4F, 0.4F) * s, Random(-0.2F, 0.2F) * s };
				p.vel = { Random(-14, 14), Random(-4, 4) };
				p.vz = Random(25, 60);
				p.gravity = -18;
				p.drag = 0.6F;
				p.life = Random(700, 1500);
				p.size0 = Random(1.2F, 1.9F);
				p.size1 = 0.3F;
				p.c0 = { 255, 210, 120 };
				p.c1 = { 200, 60, 10 };
				p.alpha = 0.9F;
				p.flame = emitter.object;
				AddParticle(p);
			}
			// The Atmosphere option's smoke (idea 11): it rises higher and spreads thinner before it's gone.
			const float smoke = atmosphere::Strength(atmosphere::Knob::Smoke) * atmosphere::Value("smoke", 1);
			const float wind = weather::Current().wind;
			for (int i = Occurrences(0.008F * s * s * (1 + 0.4F * smoke), ms); i > 0; i--) {
				Particle p;
				p.pos = emitter.pos + Vec { Random(-2, 2), -0.5F * s };
				p.vel = { Random(-6, 6) + wind * 20 * smoke, 0 };
				p.vz = Random(16, 28) * (1 + 0.3F * smoke);
				p.life = Random(1600, 2600) * (1 + 0.8F * smoke);
				p.size0 = 3;
				p.size1 = (3 + 0.9F * s) * (1 + 0.6F * smoke);
				p.c0 = { 38, 32, 30 };
				p.c1 = { 22, 20, 19 };
				p.alpha = 0.13F / (1 + 0.25F * smoke);
				p.shape = Shape::Puff;
				p.flame = emitter.object;
				AddParticle(p);
			}
			break;
		}
		case Ambient::Lava: {
			const float share = emitter.size;
			for (int i = Occurrences(0.45F * share, ms); i > 0; i--) {
				Particle p;
				p.pos = InPatch(emitter);
				p.vel = { Random(-10, 10), Random(-5, 5) };
				p.vz = Random(30, 80);
				p.gravity = -10;
				p.drag = 0.4F;
				p.life = Random(900, 1900);
				p.size0 = Random(1.3F, 2.2F);
				p.size1 = 0.3F;
				p.c0 = { 255, 200, 90 };
				p.c1 = { 190, 40, 10 };
				AddParticle(p);
			}
			for (int i = Occurrences(0.07F * share, ms); i > 0; i--) {
				// A bubble bursting: a bright ring on the surface and a few spatters.
				const Vec at = InPatch(emitter);
				AddRing(at, 1, 10, 420, 1.5F, { 255, 170, 60 }, 0.6F, false, true);
				Spray(at, 3, 15, 50, 250, 500, Shape::Streak, { 255, 225, 150 }, { 220, 60, 10 }, 1.3F, 0.4F, 70, 150, 320, 1.F, 1);
			}
			for (int i = Occurrences(0.05F * share, ms); i > 0; i--) {
				Particle p;
				p.pos = InPatch(emitter);
				p.vz = Random(12, 24);
				p.life = Random(2000, 3200);
				p.size0 = 6;
				p.size1 = 22;
				p.c0 = { 45, 30, 26 };
				p.c1 = { 25, 20, 18 };
				p.alpha = 0.1F;
				p.shape = Shape::Puff;
				AddParticle(p);
			}
			break;
		}
		case Ambient::Water:
		case Ambient::FoulWater: {
			const float share = emitter.size;
			// Foul water glints dull and sickly, not clean water's bright blue-white.
			const bool foul = emitter.kind == Ambient::FoulWater;
			for (int i = Occurrences(0.6F * share, ms); i > 0; i--) {
				// Light glinting off the surface.
				Particle p;
				p.pos = InPatch(emitter);
				p.life = Random(180, 420);
				p.size0 = Random(1.F, 1.6F);
				p.size1 = 0.3F;
				p.c0 = foul ? Rgb { 215, 225, 130 } : Rgb { 235, 250, 255 };
				p.c1 = emitter.colour;
				p.alpha = foul ? 0.45F : 0.75F;
				AddParticle(p);
			}
			for (int i = Occurrences(0.06F * share, ms); i > 0; i--)
				AddRing(InPatch(emitter), 2, 16, 1200, 1.2F, emitter.colour, 0.2F, false, true);
			break;
		}
		case Ambient::Charge:
			for (int i = Occurrences(30, ms); i > 0; i--) {
				Particle p;
				p.pos = emitter.pos + Vec { Random(-14, 14), Random(-6, 6) };
				p.vz = Random(5, 20);
				p.life = Random(500, 900);
				p.size0 = 5;
				p.size1 = 16;
				p.c0 = { 120, 105, 85 };
				p.c1 = { 70, 60, 50 };
				p.alpha = 0.3F;
				p.shape = Shape::Puff;
				AddParticle(p);
			}
			break;
		case Ambient::Ignite:
			// A slow burn, not a blast: small flames licking over the body, a few embers and thin dark smoke.
			for (int i = Occurrences(14, ms); i > 0; i--) {
				const float h = emitter.size;
				Particle p;
				p.pos = emitter.pos + Vec { Random(-0.16F, 0.16F) * h, Random(-0.1F, 0.3F) * h };
				p.vel = { Random(-3, 3), 0 };
				p.vz = Random(12, 30);
				p.drag = 2;
				p.life = Random(160, 300);
				p.size0 = Random(2, 3.2F);
				p.size1 = 0.4F;
				p.c0 = { 255, 190, 80 };
				p.c1 = { 170, 40, 10 };
				p.alpha = 0.65F;
				AddParticle(p);
			}
			for (int i = Occurrences(3, ms); i > 0; i--) {
				const float h = emitter.size;
				Particle p;
				p.pos = emitter.pos + Vec { Random(-0.15F, 0.15F) * h, Random(-0.1F, 0.2F) * h };
				p.vel = { Random(-6, 6), 0 };
				p.vz = Random(30, 55);
				p.gravity = -15;
				p.drag = 1;
				p.life = Random(400, 700);
				p.size0 = 1.4F;
				p.size1 = 0.3F;
				p.c0 = { 255, 170, 70 };
				p.c1 = { 150, 30, 5 };
				p.shape = Shape::Streak;
				AddParticle(p);
			}
			for (int i = Occurrences(2.5F, ms); i > 0; i--) {
				const float h = emitter.size;
				Particle p;
				p.pos = emitter.pos + Vec { Random(-0.12F, 0.12F) * h, Random(-0.2F, 0.05F) * h };
				p.vel = { Random(-3, 3), 0 };
				p.vz = Random(8, 16);
				p.life = Random(700, 1100);
				p.size0 = 4;
				p.size1 = 11;
				p.c0 = { 55, 45, 38 };
				p.c1 = { 30, 28, 26 };
				p.alpha = 0.18F;
				p.shape = Shape::Puff;
				AddParticle(p);
			}
			break;
		case Ambient::Shock:
			for (int i = Occurrences(7, ms); i > 0; i--) {
				const float h = emitter.size;
				const Vec a = emitter.pos + Vec { Random(-0.25F, 0.25F) * h, Random(-0.35F, 0.35F) * h };
				const Vec b = a + Vec { Random(-14, 14), Random(-14, 14) };
				AddBolt(a, b, Random(60, 120), 1.4F, ColoursOf(Element::Lightning));
			}
			break;
		case Ambient::Chill:
			for (int i = Occurrences(10, ms); i > 0; i--) {
				const float h = emitter.size;
				Particle p;
				p.pos = emitter.pos + Vec { Random(-0.25F, 0.25F) * h, Random(-0.4F, 0.1F) * h };
				p.vel = { Random(-6, 6), Random(20, 45) };
				p.life = Random(400, 800);
				p.size0 = 2.2F;
				p.size1 = 0.5F;
				p.c0 = { 235, 248, 255 };
				p.c1 = { 120, 190, 255 };
				p.alpha = 0.8F;
				p.shape = Shape::Shard;
				AddParticle(p);
			}
			break;
		case Ambient::Motes:
			for (int i = Occurrences(emitter.size, ms); i > 0; i--) {
				Particle p;
				const float angle = Random(0, 2 * Pi);
				const float r = Random(0.3F, 1.F) * emitter.spread;
				p.pos = emitter.pos + Vec { std::cos(angle) * r, std::sin(angle) * r * 0.5F };
				p.vz = Random(25, 55);
				p.gravity = -10;
				p.life = Random(700, 1300);
				p.size0 = 1.8F;
				p.size1 = 0.3F;
				p.c0 = Mix(emitter.colour, { 255, 255, 255 }, 0.4F);
				p.c1 = emitter.colour;
				p.alpha = 0.85F;
				AddParticle(p);
			}
			break;
		case Ambient::Embers:
			for (int i = Occurrences(3, ms); i > 0; i--)
				Spray(emitter.pos + Vec { Random(-10, 10), Random(-10, 10) }, 2, 40, 110, 150, 300, Shape::Streak, { 255, 230, 160 }, { 220, 90, 20 }, 1.3F, 0.4F, 20, 90, 300, 1.5F, 1);
			break;
		case Ambient::CrossFlame: {
			// Small tongues licking up off the wood, bright at the root and gone a few pixels up, and now and then an
			// ember rising off it.
			const float s = emitter.size;
			for (int i = Occurrences(11 * s, ms); i > 0; i--) {
				Particle p;
				p.pos = emitter.pos + Vec { Random(-3, 3), Random(-1.5F, 1.5F) };
				p.vel = { Random(-4, 4), 0 };
				p.vz = Random(16, 34);
				p.gravity = -10;
				p.drag = 1.5F;
				p.life = Random(200, 380);
				p.size0 = Random(2.2F, 3.4F) * s;
				p.size1 = 0.5F;
				p.c0 = { 255, 200, 100 };
				p.c1 = { 200, 55, 10 };
				p.alpha = 0.6F;
				p.flame = emitter.object;
				AddParticle(p);
			}
			for (int i = Occurrences(0.9F, ms); i > 0; i--) {
				Particle p;
				p.pos = emitter.pos + Vec { Random(-2, 2), 0 };
				p.vel = { Random(-6, 6), 0 };
				p.vz = Random(30, 50);
				p.gravity = -8;
				p.drag = 0.5F;
				p.life = Random(900, 1600);
				p.size0 = Random(1.2F, 1.8F);
				p.size1 = 0.3F;
				p.c0 = { 255, 215, 130 };
				p.c1 = { 210, 70, 15 };
				p.alpha = 0.9F;
				p.flame = emitter.object;
				AddParticle(p);
			}
			break;
		}
		case Ambient::Bonfire: {
			// POE2 Mashup: more embers than a torch's, bigger and slower, drifting up in a tall column, with soft
			// smoke rolling off the top of the flames (Curtis 2026-10-29).
			const float spread = emitter.spread;
			const float height = emitter.height;
			for (int i = Occurrences(18, ms); i > 0; i--) {
				Particle p;
				p.pos = emitter.pos + Vec { Random(-0.7F, 0.7F) * spread, Random(-3, 3) };
				p.z = Random(0, 0.4F * height);
				p.vel = { Random(-7, 7), Random(-2, 2) };
				p.vz = Random(28, 52);
				p.gravity = -6;
				p.drag = 0.35F;
				p.life = Random(1800, 3400);
				p.size0 = Random(1.8F, 2.8F);
				p.size1 = 0.5F;
				p.c0 = { 255, 215, 130 };
				p.c1 = { 210, 70, 15 };
				p.alpha = 0.95F;
				p.flame = emitter.object;
				AddParticle(p);
			}
			for (int i = Occurrences(2.2F, ms); i > 0; i--) {
				Particle p;
				p.pos = emitter.pos + Vec { Random(-0.4F, 0.4F) * spread, 0 };
				p.z = Random(0.7F, 0.95F) * height;
				p.vel = { Random(-3, 6), 0 };
				p.vz = Random(12, 20);
				p.drag = 0.1F;
				p.life = Random(3200, 4800);
				p.size0 = 6;
				p.size1 = Random(26, 36);
				p.c0 = { 40, 34, 30 };
				p.c1 = { 18, 16, 15 };
				p.alpha = 0.17F;
				p.shape = Shape::Puff;
				p.flame = emitter.object;
				AddParticle(p);
			}
			break;
		}
		}
	}
}

// POE2 Mashup: the Atmosphere option's air (step 2 of the old Diablo feel): dust and haze seen only in the light, flies,
// drips, and the marks fights leave. Looks only, with the effects' own dice; nothing here touches the game.

/** @brief The HD light was worked out this frame, so the air can read it (set each frame in Render). */
bool AirLit = false;
uint32_t LastLightCount = 0;

/** @brief Fights stir the dust up: 0 to 1, settling over about ten seconds. */
float Stir = 0;

/** @brief A speck of dust drifting in the air (idea 2). */
struct Mote {
	Vec pos;
	float z;
	Vec vel;
	float vz;
	float age;
	float life;
	float size;
	float phase;
	/** @brief One of the extra specks in the daylight down the first floor's stairs (idea 24). */
	bool day = false;
	/** @brief Thrown up by a moment (a door opening, the end of a fight): it slows, sinks and is soon gone. */
	bool settling = false;
};
std::vector<Mote> Motes;
/** @brief This frame's news from the moments (ideas 47 and 50): a fight has just ended, doors have just opened. */
bool QuietJustStarted = false;
std::vector<Point> DoorsJustOpened;

/** @brief A slow, faint puff of haze (idea 3). */
struct Wisp {
	Vec pos;
	float z;
	Vec vel;
	float age;
	float life;
	float size;
};
std::vector<Wisp> Wisps;

/** @brief A drop falling from the ceiling: water, or blood in the Butcher's room (ideas 11 and 46). */
struct Drip {
	Vec pos;
	float z;
	float vz;
	Rgb colour;
	bool blood;
};
std::vector<Drip> Drips;

/** @brief Flies circling a hanging body, a severed head or an old corpse (idea 11). */
struct Swarm {
	Vec anchor;
	float z;
	int count;
	uint32_t seed;
	/** @brief How far they've scattered from a hero close by: 0 settled, 1 scattered. */
	float scatter;
};
std::vector<Swarm> Swarms;
std::unordered_map<uint32_t, float> SwarmScatter;
/** @brief When each tile's corpse was first seen, so only old corpses draw flies. */
std::unordered_map<uint32_t, float> CorpseSeenAt;

enum class MarkKind : uint8_t {
	Blood,
	Soot,
	Frost,
};

/** @brief What a fight leaves on the floor (idea 12): drying blood, soot, melting frost. Gone with the level. */
struct Mark {
	Vec pos;
	float size;
	float born;
	Rgb colour;
	MarkKind kind;
};
std::vector<Mark> Marks;
constexpr size_t MaxMarks = 300;

float AirStrength(atmosphere::Knob knob)
{
	return AirLit ? atmosphere::Strength(knob) : 0.F;
}

/** @brief The HD light at a world point, per channel (1 full, up to hd::light::MaxLight beside a strong light). */
hd::light::Rgb LightOf(Vec pos)
{
	float x;
	float y;
	WorldToFloor(pos, x, y);
	return hd::light::At(x, y);
}

float BrightnessOf(const hd::light::Rgb &light)
{
	return std::max({ light.r, light.g, light.b });
}

/** @brief A table colour (0 to 1 a channel) in the light's own colour, at full value: the light's brightness goes in the alpha. */
Rgb InLight(const std::array<float, 3> &colour, const hd::light::Rgb &light)
{
	const float bright = std::max(BrightnessOf(light), 0.001F);
	const auto channel = [&](float c, float l) { return static_cast<uint8_t>(std::clamp(255.F * c * l / bright, 0.F, 255.F)); };
	return { channel(colour[0], light.r), channel(colour[1], light.g), channel(colour[2], light.b) };
}

float SmoothStep(float edge0, float edge1, float x)
{
	const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.F, 1.F);
	return t * t * (3 - 2 * t);
}

/** @brief How many to make this time from a rate a second (randomly rounded), not scaled by Effect Intensity. */
int AirCount(float perSecond, float ms)
{
	const float expected = std::max(perSecond, 0.F) * ms / 1000.F;
	int count = static_cast<int>(expected);
	if (Random(0, 1) < expected - static_cast<float>(count))
		count++;
	return count;
}

/** @brief A random open spot in the view (widened by margin), in world pixels; nullopt after a few tries on walls. */
std::optional<Vec> OpenSpotInView(float margin, int tries = 4)
{
	for (; tries > 0; tries--) {
		const Vec pos { Random(WeatherView.min.x - margin, WeatherView.max.x + margin), Random(WeatherView.min.y - margin, WeatherView.max.y + margin) };
		float x;
		float y;
		WorldToFloor(pos, x, y);
		const int tx = static_cast<int>(std::lround(x));
		const int ty = static_cast<int>(std::lround(y));
		if (!InDungeonBounds({ tx, ty }) || hd::light::Blocks(tx, ty))
			continue;
		return pos;
	}
	return std::nullopt;
}

/** @brief How much of the light at a world point comes from flames and other lights, not the heroes' own glows (0 to 1). */
float FlameShare(Vec pos)
{
	float x;
	float y;
	WorldToFloor(pos, x, y);
	const float all = hd::light::LinearAt(x, y);
	if (all <= 1e-4F)
		return 0;
	return std::clamp(1 - hd::light::GlowAt(x, y) / all, 0.F, 1.F);
}

/** @brief Like OpenSpotInView, but mostly where light falls, so what only shows in the light is not spent in the dark. */
std::optional<Vec> LitSpotInView(float margin, float minBright)
{
	for (int tries = 0; tries < 8; tries++) {
		const std::optional<Vec> pos = OpenSpotInView(margin, 1);
		if (pos && BrightnessOf(LightOf(*pos)) >= minBright)
			return pos;
	}
	return std::nullopt;
}

bool OutOfView(Vec pos, float margin)
{
	return pos.x < WeatherView.min.x - margin || pos.x > WeatherView.max.x + margin || pos.y < WeatherView.min.y - margin || pos.y > WeatherView.max.y + margin;
}

/** @brief How far a world point is from the hero being played, in tiles (far away when there is none). */
float TilesFromHero(Vec pos)
{
	if (MyPlayer == nullptr)
		return 1000;
	float x;
	float y;
	WorldToFloor(pos, x, y);
	const Point hero = MyPlayer->position.tile;
	return std::max(std::abs(x - static_cast<float>(hero.x)), std::abs(y - static_cast<float>(hero.y)));
}

void AddMark(Vec pos, MarkKind kind, float size, Rgb colour)
{
	if (atmosphere::Strength(atmosphere::Knob::Marks) <= 0)
		return;
	if (Marks.size() >= MaxMarks)
		Marks.erase(Marks.begin());
	Marks.push_back({ pos, size, AmbientTime, colour, kind });
}

/** @brief Fire leaves soot and cold leaves frost where it strikes; any hit stirs the dust. */
void MarkStrike(Vec pos, Element element, float size)
{
	Stir = std::min(1.F, Stir + 0.06F * size);
	if (element == Element::Fire)
		AddMark(pos, MarkKind::Soot, Random(9, 14) * std::clamp(size, 0.6F, 2.5F), { 16, 12, 10 });
	else if (element == Element::Cold)
		AddMark(pos, MarkKind::Frost, Random(9, 14) * std::clamp(size, 0.6F, 2.5F), { 205, 225, 245 });
}

/** @brief Idea 25: flames flutter as a hero or monster hurries past them. */
void AdvanceFlutter(float ms)
{
	const float strength = std::min(atmosphere::Strength(atmosphere::Knob::Flutter) * atmosphere::Value("flutter", 0), 2.F);
	if (strength <= 0) {
		if (AnyFlutter)
			Flutters.fill({});
		AnyFlutter = false;
		return;
	}
	// Whoever is on the move, in tiles.
	static std::vector<Point> movers;
	movers.clear();
	for (const Player &player : Players) {
		if (player.plractive && player.isOnActiveLevel() && player.isWalking())
			movers.push_back(player.position.tile);
	}
	for (size_t i = 0; i < ActiveMonsterCount; i++) {
		const Monster &monster = Monsters[ActiveMonsters[i]];
		if (monster.isWalking() && (monster.flags & MFLAG_HIDDEN) == 0)
			movers.push_back(monster.position.tile);
	}
	bool any = false;
	for (int i = 0; i < ActiveObjectCount; i++) {
		const int id = ActiveObjects[i];
		const Object &object = Objects[id];
		Flutter &flutter = Flutters[static_cast<size_t>(id)];
		flutter.amount = std::max(flutter.amount - ms / FlutterMs * strength, 0.F);
		if (!IsFlameObject(object)) {
			flutter.amount = 0;
			continue;
		}
		for (const Point mover : movers) {
			const auto dx = static_cast<float>(object.position.x - mover.x);
			const auto dy = static_cast<float>(object.position.y - mover.y);
			const float distance = std::sqrt(dx * dx + dy * dy);
			if (distance >= FlutterReach)
				continue;
			// All of it within a tile, less further off.
			const float push = strength * std::min((FlutterReach - distance) / (FlutterReach - 1), 1.F);
			if (push < flutter.amount)
				continue;
			flutter.amount = push;
			const Vec away = FloorToWorld(dx, dy);
			const float length = std::sqrt(away.x * away.x + away.y * away.y);
			flutter.lean = length > 0.5F ? Vec { away.x / length, away.y / length } : Vec { 0, -1 };
		}
		any = any || flutter.amount > 0;
	}
	AnyFlutter = any;
}

void AdvanceDust(float ms)
{
	const float strength = AirStrength(atmosphere::Knob::Dust);
	const float target = std::min(atmosphere::Value("dust", 0) * strength * (1 + 0.5F * Stir), 220.F);
	if (target <= 0) {
		Motes.clear();
		return;
	}
	const float dt = ms / 1000.F;
	auto spawn = [&](bool anyAge, const std::optional<Vec> &where = std::nullopt) {
		const std::optional<Vec> pos = where ? where : LitSpotInView(80, 0.3F);
		if (!pos)
			return;
		Mote mote;
		mote.day = where.has_value();
		mote.pos = *pos;
		mote.z = Random(20, 80);
		const float angle = Random(0, 2 * Pi);
		const float speed = Random(1.5F, 5);
		mote.vel = { std::cos(angle) * speed, std::sin(angle) * speed * 0.5F };
		mote.vz = Random(-1.5F, 1.5F);
		mote.life = Random(6000, 12000);
		mote.age = anyAge ? Random(0, mote.life * 0.8F) : 0;
		mote.size = Random(0.9F, 1.6F);
		mote.phase = Random(0, 2 * Pi);
		Motes.push_back(mote);
	};
	// Idea 50: when a fight ends, what it threw up drifts down through the light round the hero.
	const bool quiet = moments::Quiet();
	if (quiet)
		Stir = std::max(0.F, Stir - ms / 1200.F);
	auto throwUp = [&](Vec pos, float z, Vec vel, float vz) {
		Mote mote;
		mote.settling = true;
		mote.pos = pos;
		mote.z = z;
		mote.vel = vel;
		mote.vz = vz;
		mote.life = Random(1700, 2700);
		mote.age = 0;
		mote.size = Random(1.F, 1.8F);
		mote.phase = Random(0, 2 * Pi);
		Motes.push_back(mote);
	};
	if (QuietJustStarted) {
		for (int i = static_cast<int>(std::min(atmosphere::Value("quiet_dust", 26) * strength, 80.F)); i > 0; i--) {
			const std::optional<Vec> pos = LitSpotInView(0, 0.3F);
			if (pos && TilesFromHero(*pos) <= 7)
				throwUp(*pos, Random(45, 95), { Random(-3, 3), Random(-1.5F, 1.5F) }, -Random(10, 20));
		}
	}
	// Idea 47: a door swings open and the dust in the doorway swirls.
	for (const Point &opened : DoorsJustOpened) {
		const Vec door = TileCentre(opened);
		if (OutOfView(door, 0))
			continue;
		for (int i = static_cast<int>(std::min(atmosphere::Value("door_dust", 9) * strength, 50.F)); i > 0; i--) {
			const float angle = Random(0, 2 * Pi);
			const float speed = Random(8, 26);
			throwUp(door + Vec { Random(-12, 12), Random(-6, 6) }, Random(10, 60), { std::cos(angle) * speed, std::sin(angle) * speed * 0.5F }, Random(-5, 7));
		}
	}
	// Blending in (feel("react"), a Maybe, off until asked for): feet stir a little dust off the floor as they walk.
	const float steps = std::min(atmosphere::Setting(atmosphere::Knob::React) * atmosphere::Value("step_dust", 0.F), 3.F);
	static float sinceSteps = 0;
	sinceSteps += ms;
	if (steps > 0 && sinceSteps >= 130 && Motes.size() < 400) {
		sinceSteps = 0;
		auto step = [&](Point tile) {
			const Vec feet = TileCentre(tile);
			if (Random(0, 1) > 0.45F * steps || OutOfView(feet, 0))
				return;
			throwUp(feet + Vec { Random(-10, 10), Random(-5, 5) }, Random(1, 4), { Random(-7, 7), Random(-3.5F, 3.5F) }, Random(5, 12));
		};
		for (const Player &player : Players) {
			if (player.plractive && player.isOnActiveLevel() && player.isWalking())
				step(player.position.tile);
		}
		for (size_t i = 0; i < ActiveMonsterCount; i++) {
			const Monster &monster = Monsters[ActiveMonsters[i]];
			// (What flies stirs nothing.)
			if (monster.isWalking() && (monster.flags & MFLAG_HIDDEN) == 0 && monster.ai != MonsterAIID::Bat)
				step(monster.position.tile);
		}
	} else if (steps <= 0) {
		sinceSteps = 0;
	}
	// Arriving on a floor, the dust is already there.
	if (Motes.empty()) {
		for (int i = static_cast<int>(target); i > 0; i--)
			spawn(true);
	}
	int inDaylight = 0;
	for (const Mote &mote : Motes)
		inDaylight += mote.day ? 1 : 0;
	if (static_cast<float>(Motes.size()) - static_cast<float>(inDaylight) < target) {
		for (int i = AirCount(target / 9.F, ms); i > 0; i--)
			spawn(false);
	}
	// Idea 24: more of it drifts in the daylight that falls down the first floor's stairs.
	float dayX;
	float dayY;
	float dayReach;
	if (hd::light::Daylight(dayX, dayY, dayReach)) {
		const float more = std::min(atmosphere::Value("daylight_dust", 0) * AirStrength(atmosphere::Knob::Daylight), 60.F);
		if (more > 0 && !OutOfView(FloorToWorld(dayX, dayY), 60)) {
			const bool arriving = inDaylight == 0;
			for (int i = arriving ? static_cast<int>(more) : AirCount(more / 6.F, ms); i > 0 && static_cast<float>(inDaylight) < more; i--, inDaylight++) {
				const float angle = Random(0, 2 * Pi);
				const float out = dayReach * 0.55F * std::sqrt(Random(0, 1));
				spawn(arriving, FloorToWorld(dayX + std::cos(angle) * out, dayY + std::sin(angle) * out));
			}
		}
	}
	for (size_t i = 0; i < Motes.size();) {
		Mote &mote = Motes[i];
		mote.age += ms;
		// A slow drift with a lazy curl, rising and sinking a little.
		const float t = AmbientTime * 0.001F;
		mote.pos = mote.pos + (mote.vel + Vec { std::sin(t * 0.6F + mote.phase) * 3, std::cos(t * 0.8F + mote.phase * 1.7F) * 1.5F }) * dt;
		if (mote.settling)
			mote.vel = mote.vel * std::max(1 - 1.4F * dt, 0.F);
		// In the quiet after a fight all of it sinks a little.
		const float sink = quiet && !mote.settling ? 5.F : 0.F;
		mote.z = std::clamp(mote.z + (mote.vz - sink + std::sin(t * 0.5F + mote.phase * 2.3F) * 1.2F) * dt, mote.settling ? 4.F : 12.F, 95.F);
		if (mote.age >= mote.life || OutOfView(mote.pos, 250)) {
			Motes[i] = Motes.back();
			Motes.pop_back();
		} else {
			i++;
		}
	}
}

void AdvanceMist(float ms)
{
	const float strength = AirStrength(atmosphere::Knob::Mist);
	const float target = std::min(atmosphere::Value("mist", 0) * strength, 60.F);
	if (target <= 0) {
		Wisps.clear();
		return;
	}
	const float dt = ms / 1000.F;
	auto spawn = [&](bool anyAge) {
		const std::optional<Vec> pos = LitSpotInView(150, 0.25F);
		// Haze glows round the flames, not round a hero's own light.
		if (!pos || FlameShare(*pos) < 0.6F)
			return;
		Wisp wisp;
		wisp.pos = *pos;
		wisp.z = Random(8, 40);
		const float angle = Random(0, 2 * Pi);
		const float speed = Random(2, 5);
		wisp.vel = { std::cos(angle) * speed, std::sin(angle) * speed * 0.5F };
		wisp.life = Random(14000, 26000);
		wisp.age = anyAge ? Random(0, wisp.life * 0.8F) : 0;
		wisp.size = Random(60, 120);
		Wisps.push_back(wisp);
	};
	if (Wisps.empty()) {
		for (int i = static_cast<int>(target); i > 0; i--)
			spawn(true);
	}
	if (static_cast<float>(Wisps.size()) < target) {
		for (int i = AirCount(target / 20.F, ms); i > 0; i--)
			spawn(false);
	}
	for (size_t i = 0; i < Wisps.size();) {
		Wisp &wisp = Wisps[i];
		wisp.age += ms;
		wisp.pos = wisp.pos + wisp.vel * dt;
		if (wisp.age >= wisp.life || OutOfView(wisp.pos, 400)) {
			Wisps[i] = Wisps.back();
			Wisps.pop_back();
		} else {
			i++;
		}
	}
}

/** @brief Starts a drop over a random lit, open tile of the area (in view), at least a tile and a half from the hero. */
void StartDrip(const std::optional<WorldTileRectangle> &area, Rgb colour, bool blood)
{
	Vec pos;
	if (area) {
		const int tx = area->position.x + static_cast<int>(Random(0, static_cast<float>(area->size.width) - 0.01F));
		const int ty = area->position.y + static_cast<int>(Random(0, static_cast<float>(area->size.height) - 0.01F));
		if (hd::light::Blocks(tx, ty))
			return;
		pos = TileCentre({ tx, ty }) + Vec { Random(-14, 14), Random(-7, 7) };
		if (OutOfView(pos, 0))
			return;
	} else {
		const std::optional<Vec> spot = OpenSpotInView(-40);
		if (!spot)
			return;
		pos = *spot;
	}
	if (TilesFromHero(pos) < 1.5F || BrightnessOf(LightOf(pos)) < 0.15F)
		return;
	Drips.push_back({ pos, Random(130, 170), 0, colour, blood });
}

void AdvanceDrips(float ms)
{
	const float strength = AirStrength(atmosphere::Knob::Drips);
	if (strength > 0) {
		const std::array<float, 3> c = atmosphere::Colour("drip_colour", { 0.75F, 0.85F, 1.F });
		const Rgb water { static_cast<uint8_t>(255 * c[0]), static_cast<uint8_t>(255 * c[1]), static_cast<uint8_t>(255 * c[2]) };
		for (int i = AirCount(atmosphere::Value("drips", 0) * strength, ms); i > 0; i--)
			StartDrip(std::nullopt, water, false);
	}
	const float rooms = AirStrength(atmosphere::Knob::Rooms);
	if (rooms > 0) {
		if (const std::optional<WorldTileRectangle> room = atmosphere::ButcherRoom()) {
			const std::array<float, 3> c = atmosphere::RoomColour("butcher", "drip_colour", { 0.45F, 0.03F, 0.04F });
			const Rgb blood { static_cast<uint8_t>(255 * c[0]), static_cast<uint8_t>(255 * c[1]), static_cast<uint8_t>(255 * c[2]) };
			for (int i = AirCount(atmosphere::RoomValue("butcher", "drips", 1.5F) * rooms, ms); i > 0; i--)
				StartDrip(room, blood, true);
		}
	}
	const float dt = ms / 1000.F;
	for (size_t i = 0; i < Drips.size();) {
		Drip &drip = Drips[i];
		drip.vz -= 700 * dt;
		drip.z += drip.vz * dt;
		if (drip.z > 0) {
			i++;
			continue;
		}
		// Landed: a small ring on water, a splat of blood.
		if (drip.blood) {
			if (atmosphere::Strength(atmosphere::Knob::Marks) > 0)
				AddMark(drip.pos, MarkKind::Blood, Random(2.4F, 3.6F), drip.colour);
			else
				AddRing(drip.pos, 1, 4, 900, 0, drip.colour, 0.6F, true, true, true);
		} else {
			const hd::light::Rgb light = LightOf(drip.pos);
			const float bright = std::min(BrightnessOf(light), 1.2F);
			AddRing(drip.pos, 1, 7, 650, 1.2F, InLight({ drip.colour.r / 255.F, drip.colour.g / 255.F, drip.colour.b / 255.F }, light), 0.3F * bright, false, true);
			for (int k = 0; k < 2; k++) {
				Particle p;
				p.pos = drip.pos;
				p.vel = { Random(-12, 12), Random(-6, 6) };
				p.vz = Random(30, 55);
				p.gravity = 320;
				p.life = Random(220, 320);
				p.size0 = 0.6F;
				p.size1 = 0.3F;
				p.c0 = p.c1 = InLight({ drip.colour.r / 255.F, drip.colour.g / 255.F, drip.colour.b / 255.F }, light);
				p.alpha = 0.5F * bright;
				AddParticle(p);
			}
		}
		Drips[i] = Drips.back();
		Drips.pop_back();
	}
}

bool IsGore(const Object &object)
{
	return IsAnyOf(object._otype, OBJ_TORTURE1, OBJ_TORTURE2, OBJ_TORTURE3, OBJ_TORTURE4, OBJ_TORTURE5, OBJ_TNUDEM1, OBJ_TNUDEM2, OBJ_TNUDEM3, OBJ_TNUDEM4, OBJ_TNUDEW1, OBJ_TNUDEW2, OBJ_TNUDEW3, OBJ_DECAP);
}

/** @brief A body with no meat on it (a skeleton's bones, a stone-cursed body's shards): flies leave it be. */
bool Fleshless(int8_t corpse)
{
	const int id = corpse & 0x1F;
	if (id == 0)
		return false;
	if (id == stonendx)
		return true;
	const auto bones = [](const CMonster &type) {
		std::string path = type.data().spritePath();
		std::transform(path.begin(), path.end(), path.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return path.find("skel") != std::string::npos || path.find("bone") != std::string::npos;
	};
	for (size_t i = 0; i < LevelMonsterTypeCount; i++) {
		if (LevelMonsterTypes[i].corpseId == id)
			return bones(LevelMonsterTypes[i]);
	}
	for (size_t i = 0; i < ActiveMonsterCount; i++) {
		const Monster &monster = Monsters[ActiveMonsters[i]];
		if (monster.isUnique() && monster.corpseId == id)
			return bones(monster.type());
	}
	return false;
}

void AdvanceFlies(float ms)
{
	Swarms.clear();
	const float strength = AirStrength(atmosphere::Knob::Flies);
	if (strength <= 0)
		return;
	const float perSwarm = atmosphere::Value("flies", 1) * strength;
	if (perSwarm <= 0)
		return;
	auto add = [&](Point tile, float z) {
		const Vec anchor = TileCentre(tile);
		if (OutOfView(anchor, 60))
			return;
		const uint32_t seed = (static_cast<uint32_t>(tile.x) * 73856093U) ^ (static_cast<uint32_t>(tile.y) * 19349663U);
		const int count = static_cast<int>(std::lround(static_cast<float>(5 + seed % 5) * perSwarm));
		if (count > 0)
			Swarms.push_back({ anchor, z, std::min(count, 18), seed, 0 });
	};
	for (int i = 0; i < ActiveObjectCount; i++) {
		const Object &object = Objects[ActiveObjects[i]];
		if (!IsGore(object))
			continue;
		// The hanging bodies hang high; a severed head lies low.
		add(object.position, object._otype == OBJ_DECAP ? 14.F : 58.F);
	}
	// Corpses that have lain a while, on the tiles in view.
	float x0;
	float y0;
	float x1;
	float y1;
	float x2;
	float y2;
	float x3;
	float y3;
	WorldToFloor(WeatherView.min, x0, y0);
	WorldToFloor(WeatherView.max, x1, y1);
	WorldToFloor({ WeatherView.max.x, WeatherView.min.y }, x2, y2);
	WorldToFloor({ WeatherView.min.x, WeatherView.max.y }, x3, y3);
	const int tx0 = std::clamp(static_cast<int>(std::min({ x0, x1, x2, x3 })) - 1, 0, MAXDUNX - 1);
	const int tx1 = std::clamp(static_cast<int>(std::max({ x0, x1, x2, x3 })) + 1, 0, MAXDUNX - 1);
	const int ty0 = std::clamp(static_cast<int>(std::min({ y0, y1, y2, y3 })) - 1, 0, MAXDUNY - 1);
	const int ty1 = std::clamp(static_cast<int>(std::max({ y0, y1, y2, y3 })) + 1, 0, MAXDUNY - 1);
	for (int tx = tx0; tx <= tx1; tx++) {
		for (int ty = ty0; ty <= ty1; ty++) {
			if (dCorpse[tx][ty] == 0 || Fleshless(dCorpse[tx][ty]))
				continue;
			const uint32_t key = static_cast<uint32_t>(tx) * MAXDUNY + static_cast<uint32_t>(ty);
			const float seen = CorpseSeenAt.try_emplace(key, AmbientTime).first->second;
			if (AmbientTime - seen >= 40000)
				add({ tx, ty }, 9.F);
		}
	}
	// The nearest few only.
	constexpr size_t MaxSwarms = 6;
	if (Swarms.size() > MaxSwarms) {
		std::partial_sort(Swarms.begin(), Swarms.begin() + MaxSwarms, Swarms.end(), [](const Swarm &a, const Swarm &b) { return TilesFromHero(a.anchor) < TilesFromHero(b.anchor); });
		Swarms.resize(MaxSwarms);
	}
	// They scatter as a hero comes close and settle back after.
	const float dt = ms / 1000.F;
	for (Swarm &swarm : Swarms) {
		float &scatter = SwarmScatter[swarm.seed];
		const float wanted = std::clamp(1.8F - TilesFromHero(swarm.anchor), 0.F, 1.F);
		scatter += (wanted - scatter) * std::min(1.F, dt * (wanted > scatter ? 6.F : 1.2F));
		swarm.scatter = scatter;
	}
}

void AdvanceMarks()
{
	// Soot stays some minutes and frost melts in twenty seconds; blood stays as long as the floor.
	std::erase_if(Marks, [](const Mark &mark) {
		const float age = AmbientTime - mark.born;
		return (mark.kind == MarkKind::Soot && age > 240000) || (mark.kind == MarkKind::Frost && age > 20000);
	});
}

/** @brief The light a raindrop or its splash is seen in: the HD light where it falls, or a dull evening without it. */
// Tristram's own air (the Atmosphere option's ideas 18 to 21): mist along the stream, between the graves and out of the
// cathedral's door; glints on the stream and a little spray at the fountain; leaves in the wind. Looks only.

/** @brief A patch of low mist lying on the ground. */
struct Fog {
	Vec pos;
	Vec vel;
	float age;
	float life;
	float size;
	/** @brief It creeps out of the cathedral's door (idea 21) rather than lying by the water or the graves (idea 18). */
	bool door;
	/** @brief How much wider it gets by the end of its life, in world pixels: the door's mist spreads as it rolls out. */
	float grow = 0;
};
std::vector<Fog> Fogs;

/** @brief Light catching the moving water for a moment. */
struct Glint {
	Vec pos;
	Vec vel;
	float age;
	float life;
	float length;
};
std::vector<Glint> Glints;

/** @brief A drop thrown up by the fountain. */
struct FountainDrop {
	Vec pos;
	Vec vel;
	float z;
	float vz;
	float age;
	float life;
};
std::vector<FountainDrop> Sprays;

/** @brief A dead leaf tumbling over the ground with the wind. */
struct Leaf {
	Vec pos;
	Vec vel;
	float age;
	float life;
	float phase;
	float hop;
	/** @brief From the foot of its blade to the tip, in world pixels. */
	float length;
	std::array<float, 3> colour;
};
std::vector<Leaf> Leaves;

/** @brief The tiles of Tristram's stream, found once for the town. */
std::vector<Point> StreamTiles;
bool StreamFound = false;

/**
 * @brief Whether a town tile is the stream's water. Town's water isn't drawn in the palette's moving colours, so it is
 * known by its pieces: the stream's (259 to 364 of town's tile set) where nothing can walk. The town's map uses the same
 * pieces as filler under the roofs of the houses, all of them west of the stream (x under 60).
 */
bool IsStreamTile(int x, int y)
{
	if (leveltype != DTYPE_TOWN || x < 60 || x >= MAXDUNX || y < 0 || y >= MAXDUNY)
		return false;
	const int piece = dPiece[x][y];
	return piece >= 259 && piece <= 364 && TileHasAny(Point { x, y }, TileProperties::Solid);
}

/** @brief One bit for each pixel of a stream piece's floor diamond (64 by 32): set where the game's own picture is water. */
struct WaterMask {
	std::array<uint64_t, 32> rows {};
	/** @brief The piece's floor as the game draws it in town (its colours' numbers; 0 outside the diamond), row by row. */
	std::array<uint8_t, 64 * 32> picture {};
	/** @brief Each row's drawn part: its first pixel, and one past its last. */
	std::array<uint8_t, 32> first {};
	std::array<uint8_t, 32> last {};
};
std::unordered_map<int, WaterMask> WaterMasks;

/** @brief Water in the town's own colours: half as blue again as it is red or green, where the banks are brown and purple, the grass green and the stones grey. */
bool IsWaterColour(const SDL_Color &c)
{
	return c.b >= 16 && 100 * c.b >= 145 * std::max(c.r, c.g);
}

/**
 * @brief A piece's floor as the game draws it, fully lit: a 64 by 32 picture in the level's colours' numbers, 0 outside
 * its diamond. (The HD art is the same picture, redrawn, so what is where in it holds for both.)
 */
SDLSurfaceUniquePtr PieceFloorPicture(int piece)
{
	constexpr int Width = 2 * DunFrameWidth;
	constexpr int Height = DunFrameHeight;
	// Drawn in the middle of a wider picture, so anything drawn past the diamond lands in the margin, never past the end
	// of the picture (drawing a floor as the wrong kind of block once ran far past it and broke the game).
	constexpr int Margin = 64;
	SDLSurfaceUniquePtr padded = SDLWrap::CreateRGBSurfaceWithFormat(0, Width + 2 * Margin, Height + 2 * Margin, 8, SDL_PIXELFORMAT_INDEX8);
	std::memset(padded->pixels, 0, static_cast<size_t>(padded->pitch) * (Height + 2 * Margin));
	const Surface whole(padded.get());
	const Surface out = whole.subregion(Margin, Margin, Width, Height);
	static std::vector<uint8_t> unlit;
	const size_t size = static_cast<size_t>(whole.pitch()) * (whole.h() + 1);
	if (unlit.size() < size)
		unlit.assign(size, 0);
	const Lightmap lightmap(whole.at(0, 0), std::span<const uint8_t>(unlit.data(), size), static_cast<uint16_t>(whole.pitch()), LightTables, FullyLitLightTable, FullyDarkLightTable);
	for (int half = 0; half < 2; half++) {
		const LevelCelBlock block { DPieceMicros[piece].mt[half] };
		if (!block.hasValue())
			continue;
		// As the game draws a floor (DrawFloorTile): always its two triangles, whatever the block says it is. A floor with
		// plants on it says it is a see-through square, but its floor is stored as a triangle all the same.
		RenderTileFrame(out, lightmap, Point { static_cast<int>(half * DunFrameWidth), Height - 1 }, half == 0 ? TileType::LeftTriangle : TileType::RightTriangle, GetDunFrame(pDungeonCels.get(), block.frame()), DunFrameTriangleHeight, MaskType::Solid, FullyLitLightTable);
	}
	SDLSurfaceUniquePtr surface = SDLWrap::CreateRGBSurfaceWithFormat(0, Width, Height, 8, SDL_PIXELFORMAT_INDEX8);
	for (int y = 0; y < Height; y++)
		std::memcpy(static_cast<uint8_t *>(surface->pixels) + static_cast<ptrdiff_t>(y) * surface->pitch, static_cast<const uint8_t *>(padded->pixels) + static_cast<ptrdiff_t>(y + Margin) * padded->pitch + Margin, Width);
	return surface;
}

/**
 * @brief Where a stream piece is water and where it is bank, read once from the game's own picture of its floor (the
 * HD art is the same picture, redrawn). Rain's rings spread only on the water (Curtis 2026-11-14: they lay over the
 * whole tile, banks and all).
 */
const WaterMask &WaterMaskOf(int piece)
{
	auto [it, inserted] = WaterMasks.try_emplace(piece);
	WaterMask &mask = it->second;
	if (!inserted || pDungeonCels == nullptr)
		return mask;
	constexpr int Width = 2 * DunFrameWidth;
	constexpr int Height = DunFrameHeight;
	SDLSurfaceUniquePtr surface = PieceFloorPicture(piece);
	for (int y = 0; y < Height; y++) {
		const uint8_t *row = static_cast<const uint8_t *>(surface->pixels) + static_cast<ptrdiff_t>(y) * surface->pitch;
		std::memcpy(&mask.picture[static_cast<size_t>(y) * Width], row, Width);
		int first = 0;
		while (first < Width && row[first] == 0)
			first++;
		int last = Width;
		while (last > first && row[last - 1] == 0)
			last--;
		mask.first[static_cast<size_t>(y)] = static_cast<uint8_t>(first);
		mask.last[static_cast<size_t>(y)] = static_cast<uint8_t>(last);
	}
	// The picture is dithered, so a pixel counts as water when most of those round it are water-coloured.
	std::array<std::array<bool, Width>, Height> blue {};
	for (int y = 0; y < Height; y++) {
		const uint8_t *row = static_cast<const uint8_t *>(surface->pixels) + static_cast<ptrdiff_t>(y) * surface->pitch;
		for (int x = 0; x < Width; x++)
			blue[static_cast<size_t>(y)][static_cast<size_t>(x)] = row[x] != 0 && IsWaterColour(logical_palette[row[x]]);
	}
	for (int y = 0; y < Height; y++) {
		const uint8_t *row = static_cast<const uint8_t *>(surface->pixels) + static_cast<ptrdiff_t>(y) * surface->pitch;
		for (int x = 0; x < Width; x++) {
			if (row[x] == 0)
				continue;
			int drawn = 0;
			int wet = 0;
			for (int ny = std::max(y - 2, 0); ny <= std::min(y + 2, Height - 1); ny++) {
				const uint8_t *near = static_cast<const uint8_t *>(surface->pixels) + static_cast<ptrdiff_t>(ny) * surface->pitch;
				for (int nx = std::max(x - 2, 0); nx <= std::min(x + 2, Width - 1); nx++) {
					if (near[nx] == 0)
						continue;
					drawn++;
					if (blue[static_cast<size_t>(ny)][static_cast<size_t>(nx)])
						wet++;
				}
			}
			if (wet * 10 >= drawn * 6)
				mask.rows[static_cast<size_t>(y)] |= uint64_t { 1 } << x;
		}
	}
	return mask;
}

// The crack in Tristram's ground that leads down to Hell, south-west by Pepin's (Curtis
// 2026-11-28: "for a crack in the earth to HELL this should have a little more JUICE"). Its art paints it red inside
// and nothing more; here the fire down in it lives: a slow glow moving along it and breathing, its red light on the
// ground, people and smoke round it, dark smoke curling up out of it with ash drifting down round it, the air over it
// wavering in the heat, steam where the rain falls into it, now and then a deeper surge as if something below stirred,
// and now and then a shadow sliding along under the glow, as if something passed beneath. No sparks: it is a way down
// to Hell, not a lava pool (Curtis 2026-11-29, his picks 1, 2 and 4). The crack's hot parts are found in the game's
// own picture of its pieces, so all of it follows the art, opened or closed. Looks only (feel "hellcrack").

/** @brief A small patch of the crack that is red-hot in its art: where (world pixels, on the floor), how hot (0 to 1), and how far along the crack. */
struct CrackHeat {
	Vec at;
	float heat;
	float along;
};

struct HellCrackState {
	/** @brief The pieces of the area it is in when it was last looked for: a change (the Hive opened) finds it again. */
	uint64_t key = 0;
	bool found = false;
	std::vector<CrackHeat> hot;
	/** @brief Its middle and the way it runs, and its half length, in world pixels. */
	Vec middle;
	Vec way { 1, 0 };
	float half = 0;
	/** @brief A surge: how strong it is now (1 at its start, dying away) and the ambient time of the next. */
	float surge = 0;
	float nextSurge = 0;
	/**
	 * @brief Something passing under it: the ambient time its shadow set off along the crack (below 0 while none is),
	 * which way it goes (1 or -1), how long it takes, and the ambient time of the next.
	 */
	float shadowFrom = -1;
	float shadowWay = 1;
	float shadowMs = 3000;
	float nextShadow = 0;
};
HellCrackState HellCrack;

/** @brief Red-hot in the town's colours: strongly red, far more than it is green or blue (the town has no other such colour there). */
bool IsCrackHot(const SDL_Color &c)
{
	return c.r >= 72 && 10 * c.r >= 18 * std::max(c.g, c.b);
}

/** @brief A red-hot pixel of a piece's floor: where in its picture, and how hot (0 to 1). */
struct HotPixel {
	uint8_t x;
	uint8_t y;
	float heat;
};

/** @brief The red-hot floor pixels of each piece round the crack, read once from its picture. */
std::unordered_map<int, std::vector<HotPixel>> PieceHeat;
const void *PieceHeatCels = nullptr;

const std::vector<HotPixel> &HotPixelsOf(int piece)
{
	if (PieceHeatCels != pDungeonCels.get()) {
		PieceHeat.clear();
		PieceHeatCels = pDungeonCels.get();
	}
	auto [it, inserted] = PieceHeat.try_emplace(piece);
	if (!inserted)
		return it->second;
	const SDLSurfaceUniquePtr picture = PieceFloorPicture(piece);
	for (int py = 0; py < DunFrameHeight; py++) {
		const uint8_t *row = static_cast<const uint8_t *>(picture->pixels) + static_cast<ptrdiff_t>(py) * picture->pitch;
		for (int px = 0; px < 2 * DunFrameWidth; px++) {
			if (row[px] == 0)
				continue;
			const SDL_Color &c = logical_palette[row[px]];
			if (IsCrackHot(c))
				it->second.push_back({ static_cast<uint8_t>(px), static_cast<uint8_t>(py), std::min((static_cast<float>(c.r) - 40.F) / 160.F, 1.F) });
		}
	}
	return it->second;
}

/**
 * @brief Where the crack is in town (tiles): the way down to Hell, south-west by Pepin's, open once a hero has been
 * down to Hell (until then the game lays plain ground over it). It was first looked for at the Hive's way in by the
 * stream, so it was never found (Curtis 2026-11-29: "why no hell portal effect?").
 */
constexpr int CrackX0 = 32;
constexpr int CrackX1 = 49;
constexpr int CrackY0 = 72;
constexpr int CrackY1 = 85;

/** @brief Finds the crack's hot parts in the game's own picture of the pieces there, once (and again if they change). */
void FindHellCrack()
{
	HellCrackState &crack = HellCrack;
	if (leveltype != DTYPE_TOWN || pDungeonCels == nullptr) {
		crack.found = false;
		crack.key = 0;
		return;
	}
	uint64_t key = 1469598103934665603ULL;
	for (int x = CrackX0; x <= CrackX1; x++) {
		for (int y = CrackY0; y <= CrackY1; y++)
			key = (key ^ static_cast<uint64_t>(dPiece[x][y] + 7)) * 1099511628211ULL;
	}
	if (key == crack.key)
		return;
	crack.key = key;
	crack.hot.clear();
	crack.found = false;
	// The hot pixels, gathered into small patches fixed to the ground: for each, the sum of where its hot pixels are,
	// of how hot they are, and how many of them there are.
	constexpr int Patch = 6;
	constexpr float PatchArea = Patch * Patch;
	const auto cellOf = [](int cx, int cy) { return (static_cast<int64_t>(cx) << 32) ^ static_cast<int64_t>(static_cast<uint32_t>(cy)); };
	std::unordered_map<int64_t, std::array<float, 4>> patches;
	for (int x = CrackX0; x <= CrackX1; x++) {
		for (int y = CrackY0; y <= CrackY1; y++) {
			const int piece = dPiece[x][y];
			if (piece < 0)
				continue;
			const std::vector<HotPixel> &hot = HotPixelsOf(piece);
			if (hot.empty())
				continue;
			// The game draws a piece's floor a pixel lower than its middle says (as OnWater).
			const Vec corner = TileCentre({ x, y }) - Vec { static_cast<float>(DunFrameWidth), DunFrameHeight / 2.F - 1 };
			for (const HotPixel &pixel : hot) {
				const Vec at = corner + Vec { pixel.x + 0.5F, pixel.y + 0.5F };
				std::array<float, 4> &sum = patches[cellOf(static_cast<int>(std::floor(at.x / Patch)), static_cast<int>(std::floor(at.y / Patch)))];
				sum[0] += at.x;
				sum[1] += at.y;
				sum[2] += pixel.heat;
				sum[3] += 1;
			}
		}
	}
	// Where at least a quarter of the patch is red-hot, and a few pixels of it.
	std::unordered_map<int64_t, int> group;
	for (const auto &[cell, sum] : patches) {
		if (sum[3] >= 3 && sum[3] >= PatchArea * 0.25F)
			group[cell] = -1;
	}
	// Patches a step or two apart belong together; the biggest such group is the crack, and a stray red pixel never is.
	int best = -1;
	size_t bestSize = 0;
	int groups = 0;
	std::vector<int64_t> stack;
	for (auto &[cell, id] : group) {
		if (id >= 0)
			continue;
		const int mine = groups++;
		size_t size = 0;
		id = mine;
		stack.assign(1, cell);
		while (!stack.empty()) {
			const int64_t at = stack.back();
			stack.pop_back();
			size++;
			const int cx = static_cast<int>(at >> 32);
			const int cy = static_cast<int32_t>(static_cast<uint32_t>(at));
			for (int dx = -2; dx <= 2; dx++) {
				for (int dy = -2; dy <= 2; dy++) {
					const auto near = group.find(cellOf(cx + dx, cy + dy));
					if (near == group.end() || near->second >= 0)
						continue;
					near->second = mine;
					stack.push_back(near->first);
				}
			}
		}
		if (size > bestSize) {
			bestSize = size;
			best = mine;
		}
	}
	float weight = 0;
	Vec middle {};
	for (const auto &[cell, id] : group) {
		if (id != best)
			continue;
		const std::array<float, 4> &sum = patches[cell];
		const float heat = std::clamp(sum[2] / sum[3] * std::min(sum[3] / (PatchArea * 0.6F), 1.F), 0.2F, 1.F);
		const Vec at = Vec { sum[0], sum[1] } * (1 / sum[3]);
		crack.hot.push_back({ at, heat, 0 });
		middle = middle + at * heat;
		weight += heat;
	}
	// A real crack is long: a little group of red is something else (a cloak, a flower).
	if (crack.hot.size() < 8 || weight <= 0) {
		crack.hot.clear();
		return;
	}
	// Keep the patches in one order whatever the map's order was, so the same crack always looks the same.
	std::sort(crack.hot.begin(), crack.hot.end(), [](const CrackHeat &l, const CrackHeat &r) { return l.at.y != r.at.y ? l.at.y < r.at.y : l.at.x < r.at.x; });
	middle = middle * (1 / weight);
	// The way it runs: the long axis of its hot parts.
	float xx = 0;
	float xy = 0;
	float yy = 0;
	for (const CrackHeat &h : crack.hot) {
		const Vec d = h.at - middle;
		xx += d.x * d.x * h.heat;
		xy += d.x * d.y * h.heat;
		yy += d.y * d.y * h.heat;
	}
	const float angle = 0.5F * std::atan2(2 * xy, xx - yy);
	crack.middle = middle;
	crack.way = { std::cos(angle), std::sin(angle) };
	crack.half = 0;
	for (CrackHeat &h : crack.hot) {
		const Vec d = h.at - middle;
		h.along = d.x * crack.way.x + d.y * crack.way.y;
		crack.half = std::max(crack.half, std::abs(h.along));
	}
	crack.found = true;
	crack.nextSurge = AmbientTime + Random(6000, 14000);
	crack.shadowFrom = -1;
	crack.nextShadow = AmbientTime + Random(5000, 12000);
}

/** @brief How much of the crack's glow the shadow passing under it hides at a place along it now, 0 to 1. */
float CrackShadow(float along)
{
	const HellCrackState &crack = HellCrack;
	if (crack.shadowFrom < 0)
		return 0;
	const float t = (AmbientTime - crack.shadowFrom) / crack.shadowMs;
	if (t < 0 || t > 1)
		return 0;
	// It comes in from past one end and goes out past the other, a long soft shape, slowing a little in the middle.
	const float eased = t + 0.08F * std::sin(2 * Pi * t);
	const float reach = crack.half + 40;
	const float at = crack.shadowWay * (-reach + 2 * reach * eased);
	const float d = (along - at) / 26.F;
	return 0.8F * std::exp(-d * d);
}

/**
 * @brief How bright the crack's fire is at a place along it now, against its usual (about 1): a slow swell that rolls
 * along the crack every seven seconds or so, a quicker stir on top of it, and a surge when one comes.
 */
float CrackGlow(float along, float surge)
{
	const float t = AmbientTime;
	const float roll = 0.5F + 0.5F * std::sin(t * 0.0009F - along * 0.045F);
	const float stir = 0.5F + 0.5F * std::sin(t * 0.0023F + along * 0.13F + 1.7F);
	return (0.55F + 0.55F * roll + 0.2F * stir + 1.1F * surge) * (1 - CrackShadow(along));
}

/** @brief The crack's hot parts, chosen as often as they're hot: where embers, smoke and steam come out of it. */
const CrackHeat &RandomCrackHeat()
{
	const std::vector<CrackHeat> &hot = HellCrack.hot;
	for (int tries = 0; tries < 4; tries++) {
		const CrackHeat &h = hot[static_cast<size_t>(Random(0, static_cast<float>(hot.size()) - 0.001F))];
		if (Random(0, 1) < h.heat)
			return h;
	}
	return hot[static_cast<size_t>(Random(0, static_cast<float>(hot.size()) - 0.001F))];
}

/** @brief Smoke and ash out of the crack, steam where the rain falls into it, now and then a surge from below, and now and then a shadow passing under it. */
void EmitHellCrack(float ms)
{
	const float strength = atmosphere::Strength(atmosphere::Knob::HellCrack);
	if (strength <= 0 || leveltype != DTYPE_TOWN) {
		HellCrack.surge = 0;
		return;
	}
	FindHellCrack();
	HellCrackState &crack = HellCrack;
	if (!crack.found)
		return;
	crack.surge *= std::exp(-ms / 900.F);
	bool surging = false;
	if (AmbientTime >= crack.nextSurge) {
		crack.surge = 1;
		surging = true;
		crack.nextSurge = AmbientTime + Random(0.6F, 1.4F) * 1000 * atmosphere::Value("crack_surge_s", 15) / std::max(std::min(strength, 2.F), 0.5F);
	}
	// Now and then something passes under it: its shadow slides along beneath the glow (CrackShadow), and the light on
	// the ground dims with it.
	const float shadowEvery = atmosphere::Value("crack_shadow_s", 30);
	if (shadowEvery > 0 && crack.shadowFrom < 0 && AmbientTime >= crack.nextShadow) {
		crack.shadowFrom = AmbientTime;
		crack.shadowWay = Random(0, 1) < 0.5F ? -1.F : 1.F;
		crack.shadowMs = Random(2400, 4200);
	}
	if (crack.shadowFrom >= 0 && AmbientTime > crack.shadowFrom + crack.shadowMs) {
		crack.shadowFrom = -1;
		crack.nextShadow = AmbientTime + Random(0.6F, 1.4F) * 1000 * std::max(shadowEvery, 3.F);
	}
	const float size = std::max(crack.half / 40.F, 1.F);
	const weather::State &sky = weather::Current();
	const float wind = sky.wind;
	// Smoke, dark and thick, curling slowly up out of it, lit red from below where it leaves the crack; a surge heaves
	// up a belch of it.
	const float many = strength * atmosphere::Value("crack_smoke", 1);
	const int smoke = Occurrences(2.6F * size * many * (1 + 1.5F * crack.surge), ms) + (surging ? static_cast<int>(8 * size * std::min(many, 2.F)) : 0);
	for (int i = 0; i < smoke; i++) {
		const CrackHeat &h = RandomCrackHeat();
		Particle p;
		p.pos = h.at + Vec { Random(-3, 3), Random(-1, 1) };
		p.vel = { Random(-6, 6) + wind * 14, 0 };
		p.vz = Random(12, 22) * (1 + 0.8F * crack.surge);
		p.drag = 0.15F;
		p.life = Random(4200, 6800);
		p.size0 = Random(5, 7);
		p.size1 = Random(28, 42);
		p.c0 = { 125, 38, 20 };
		p.c1 = { 18, 16, 17 };
		p.alpha = Random(0.32F, 0.45F);
		p.shape = Shape::Puff;
		AddParticle(p);
	}
	// Ash: pale flakes drifting down round it out of the smoke, settling on the ground for a moment before they're gone.
	const float ash = strength * atmosphere::Value("crack_ash", 1);
	for (int i = Occurrences(3.5F * size * ash, ms); i > 0; i--) {
		const float side = Random(-1, 1) * (crack.half + 50);
		Particle p;
		p.pos = crack.middle + crack.way * side + Vec { Random(-30, 30), Random(-18, 18) };
		p.z = Random(50, 120);
		p.vel = { Random(-5, 5) + wind * 20, Random(-2, 2) };
		p.vz = Random(-9, -4);
		p.gravity = 1.5F;
		p.drag = 0.3F;
		p.life = Random(6000, 9000);
		p.size0 = Random(0.6F, 1.1F);
		p.size1 = p.size0 * 0.8F;
		p.c0 = { 112, 106, 100 };
		p.c1 = { 70, 67, 65 };
		p.alpha = Random(0.45F, 0.7F);
		p.shape = Shape::Chunk;
		AddParticle(p);
	}
	// Rain falling into it boils off as steam, pale, quick and thin, more the harder it rains.
	if (sky.kind == weather::Kind::Rain && sky.strength > 0.02F) {
		for (int i = Occurrences(5.F * size * sky.strength * std::min(strength, 2.F), ms); i > 0; i--) {
			const CrackHeat &h = RandomCrackHeat();
			Particle p;
			p.pos = h.at + Vec { Random(-3, 3), Random(-1.5F, 1.5F) };
			p.vel = { Random(-5, 5) + wind * 26, 0 };
			p.vz = Random(22, 40);
			p.life = Random(1300, 2300);
			p.size0 = 3;
			p.size1 = Random(12, 18);
			p.c0 = { 200, 160, 145 };
			p.c1 = { 120, 112, 112 };
			p.alpha = 0.1F;
			p.shape = Shape::Puff;
			AddParticle(p);
		}
	}
}

/** @brief Whether a point on the ground lies on the stream's water itself, not its bank. */
bool OnWater(Vec pos)
{
	float x;
	float y;
	WorldToFloor(pos, x, y);
	const Point tile { static_cast<int>(std::lround(x)), static_cast<int>(std::lround(y)) };
	if (!IsStreamTile(tile.x, tile.y))
		return false;
	// The game draws a piece's floor a pixel lower than its middle says.
	const Vec corner = TileCentre(tile) - Vec { static_cast<float>(DunFrameWidth), DunFrameHeight / 2.F - 1 };
	const int px = static_cast<int>(std::floor(pos.x - corner.x));
	const int py = static_cast<int>(std::floor(pos.y - corner.y));
	if (px < 0 || px >= 2 * DunFrameWidth || py < 0 || py >= DunFrameHeight)
		return false;
	return (WaterMaskOf(dPiece[tile.x][tile.y]).rows[static_cast<size_t>(py)] >> px & 1) != 0;
}

/** @brief Whether a ring of that reach round a point stays on the water. */
bool RingOnWater(Vec pos, float reach)
{
	return OnWater(pos) && OnWater(pos + Vec { reach, 0 }) && OnWater(pos - Vec { reach, 0 }) && OnWater(pos + Vec { 0, reach * 0.5F }) && OnWater(pos - Vec { 0, reach * 0.5F });
}

const std::vector<Point> &Stream()
{
	if (!StreamFound) {
		StreamFound = true;
		StreamTiles.clear();
		for (int x = 60; x < MAXDUNX; x++) {
			for (int y = 0; y < MAXDUNY; y++) {
				if (IsStreamTile(x, y))
					StreamTiles.push_back({ x, y });
			}
		}
	}
	return StreamTiles;
}

/** @brief The town's graveyard beside the cathedral, and the fountain in the square (its four tiles' middle), in tiles. */
constexpr int GraveyardX0 = 31;
constexpr int GraveyardY0 = 15;
constexpr int GraveyardX1 = 45;
constexpr int GraveyardY1 = 29;
constexpr float FountainX = 60.5F;
constexpr float FountainY = 70.5F;

/** @brief The fountain runs clean: not while the Poisoned Water Supply is still to be cleansed. */
bool FountainRuns()
{
	return IsNoneOf(Quests[Q_PWATER]._qactive, QUEST_INIT, QUEST_ACTIVE);
}

hd::light::Rgb RainLight(Vec pos)
{
	if (!AirLit)
		return { 0.5F, 0.56F, 0.66F };
	return LightOf(pos);
}

/** @brief How far a raindrop's ring spreads on the stream, in world pixels. */
constexpr float RainRingReach = 6;

/** @brief A raindrop lands: on open ground in view and in some light, a few droplets jump up for a moment. */
void LandDrop(const Drop &drop, const std::array<float, 3> &tint)
{
	if (Splashes.size() >= 1500 || OutOfView(drop.pos, 8))
		return;
	if (Random(0, 1) > 0.75F * atmosphere::Value("rain_splash", 1.F) * std::min(1.F, Intensity()))
		return;
	float x;
	float y;
	WorldToFloor(drop.pos, x, y);
	const int tx = static_cast<int>(std::lround(x));
	const int ty = static_cast<int>(std::lround(y));
	// On the stream's water a ring spreads where it falls (idea 19), and only where the whole ring stays on the water.
	// On its banks the drop splashes as on any ground.
	const bool stream = AirLit && IsStreamTile(tx, ty);
	const bool water = stream && atmosphere::Strength(atmosphere::Knob::Water) > 0 && RingOnWater(drop.pos, RainRingReach);
	if (stream && !water && OnWater(drop.pos))
		return;
	if (AirLit && !stream && hd::light::Blocks(tx, ty))
		return;
	const hd::light::Rgb light = RainLight(drop.pos);
	const float lit = std::min(BrightnessOf(light), 1.3F);
	if (lit < 0.08F)
		return;
	if (water) {
		Splashes.push_back({ drop.pos, 0, Random(450, 700), NextRandom() | 1, InLight(tint, light), 0.08F + 0.4F * lit, true });
		return;
	}
	Splashes.push_back({ drop.pos, 0, Random(130, 220), NextRandom() | 1, InLight(tint, light), 0.1F + 0.55F * lit });
}

/** @brief A tile's length stood upright, in world pixels (the view looks down at 30 degrees: 45.25 x cos 30). */
constexpr float TileTall = 39.F;

/** @brief How wet the town's ground looks: the weather's wetness by the Atmosphere option's wet switch (it needs the HD light's lamps). */
float Wetness()
{
	if (!AirLit || !weather::Enabled() || !weather::Outdoors())
		return 0;
	return weather::Current().wet * atmosphere::Strength(atmosphere::Knob::Wet);
}

/**
 * @brief Water runs off the roofs (idea 23): drops fall from the eaves over the lamps and lit windows, where there is
 * light to see them by, while the ground is wet: in the rain and for a few minutes after it stops.
 */
void AdvanceRoofDrips(float ms)
{
	const float wet = Wetness();
	const float rate = atmosphere::Value("roof_drips", 1.2F) * wet;
	if (rate <= 0.01F)
		return;
	std::array<hd::light::Lamp, 32> lamps;
	const int count = hd::light::Lamps(lamps.data(), static_cast<int>(lamps.size()));
	const std::array<float, 3> tint = atmosphere::Colour("rain_colour", { 0.74F, 0.82F, 0.95F });
	const Rgb water { static_cast<uint8_t>(255 * tint[0]), static_cast<uint8_t>(255 * tint[1]), static_cast<uint8_t>(255 * tint[2]) };
	for (int i = 0; i < count; i++) {
		const hd::light::Lamp &lamp = lamps[static_cast<size_t>(i)];
		const float out = std::hypot(lamp.outX, lamp.outY);
		if (out < 0.01F || OutOfView(FloorToWorld(lamp.x, lamp.y), 120))
			continue;
		for (int n = Occurrences(rate, ms); n > 0; n--) {
			// Along the wall the lamp hangs on, a little out from it.
			const float along = Random(-1.6F, 1.6F);
			const float off = Random(0.15F, 0.45F);
			const float x = lamp.x - lamp.outY / out * along + lamp.outX / out * off;
			const float y = lamp.y + lamp.outX / out * along + lamp.outY / out * off;
			if (hd::light::Blocks(static_cast<int>(std::lround(x)), static_cast<int>(std::lround(y))))
				continue;
			Drips.push_back({ FloorToWorld(x, y), (lamp.height + 0.7F) * TileTall * Random(0.95F, 1.1F), 0, water, false });
		}
	}
}

/** @brief Lets drops fall and land: new ones over the view, splashes where the rain hits the ground. */
void AdvanceWeather(float ms)
{
	const weather::State &w = weather::Current();
	const bool snow = w.kind == weather::Kind::Snow;
	const float width = WeatherView.max.x - WeatherView.min.x;
	const float height = WeatherView.max.y - WeatherView.min.y;
	const std::array<float, 3> tint = atmosphere::Colour("rain_colour", { 0.74F, 0.82F, 0.95F });
	if (w.strength > 0 && width > 0 && height > 0) {
		// Drops a second over a million world pixels. Rain is a great many faint drops, not a few bright ones: a shower
		// starts thin and a downpour fills the air.
		const float perMillion = snow ? 160 * w.strength : (1100 * w.strength + 3200 * w.strength * w.strength) * atmosphere::Value("rain_drops", 1.F);
		const float area = (width + 400) * (height + 100) / 1000000.F;
		const int room = Scaled(6000) - static_cast<int>(Drops.size());
		for (int i = std::min(room, Occurrences(perMillion * area, ms)); i > 0; i--) {
			Drop drop;
			drop.pos = { Random(WeatherView.min.x - 200, WeatherView.max.x + 200), Random(WeatherView.min.y, WeatherView.max.y + 100) };
			drop.snow = snow;
			if (snow) {
				drop.z = Random(250, 450);
				drop.vz = Random(-95, -55);
				drop.vx = w.wind * 110 + Random(-15, 15);
				drop.size = Random(1.1F, 2.4F);
			} else {
				// Most fall far off; a few pass close to the eye, bigger, faster and softer.
				const float near = Random(0, 1);
				drop.depth = near * near * near;
				drop.z = Random(300, 480) + 140 * drop.depth;
				// A drizzle's drops are small and fall slower than a downpour's.
				drop.vz = -(950 + 700 * drop.depth) * (0.68F + 0.47F * w.strength) * Random(0.9F, 1.1F);
				drop.vx = w.wind * (300 + 260 * drop.depth) + Random(-18, 18);
				drop.size = 0.45F + 1.1F * drop.depth;
				// Most are faint and a few catch the light.
				const float glint = Random(0, 1);
				drop.bright = 0.3F + 0.7F * glint * glint;
			}
			drop.sway = Random(0, 2 * Pi);
			Drops.push_back(drop);
		}
	}
	const float dt = ms / 1000.F;
	for (size_t i = 0; i < Drops.size();) {
		Drop &drop = Drops[i];
		drop.age += ms;
		drop.z += drop.vz * dt;
		drop.pos.x += drop.vx * dt;
		if (drop.snow)
			drop.pos.x += std::sin(drop.sway + AmbientTime * 0.0025F) * 22 * dt;
		const bool gone = drop.pos.x < WeatherView.min.x - 300 || drop.pos.x > WeatherView.max.x + 300;
		if (drop.z <= 0 || gone) {
			if (!gone && !drop.snow)
				LandDrop(drop, tint);
			Drops[i] = Drops.back();
			Drops.pop_back();
		} else {
			i++;
		}
	}
	for (size_t i = 0; i < Splashes.size();) {
		Splashes[i].age += ms;
		if (Splashes[i].age >= Splashes[i].life) {
			Splashes[i] = Splashes.back();
			Splashes.pop_back();
		} else {
			i++;
		}
	}
	AdvanceRoofDrips(ms);
}

/**
 * @brief Water on the screen, as on a window between the eye and Tristram (Curtis 2026-11-20: "enough to tell it's
 * raining, but not enough to distract"; of drops painted from one picture, "the exact same water blob"; and 2026-11-21, of
 * drops each drawn as a lens of its own: "very visible globs", "each isn't organic enough", "the drip down part looks
 * terrible", "all of it needs to be much smoother", "rain should pool together in areas when it lands on the screen
 * close to each other").
 *
 * So the water is one sheet, and all that is kept here is where it lies: round pieces, each a middle and a radius.
 * RenderLens adds them up into one surface, so pieces that touch are one pool with whatever outline the water makes and
 * no piece has an edge of its own. Whatever a piece does it does smoothly: it spreads as it lands, is drawn towards
 * water it touches, and shrinks away as it dries. Kept in the UI's pixels.
 */
enum class LensKind : uint8_t {
	/** @brief A droplet too small to do anything but sit and dry. */
	Speck,
	/** @brief A drop, or one lobe of a pool. */
	Drop,
	/** @brief A bead left where the track of a run drew itself together. */
	Pearl,
	/** @brief The film just behind a run: it thins and is gone in a moment. */
	Thread,
	/** @brief Water on its way into a bigger piece: it shrinks as it is drawn in. */
	Ghost,
};

struct LensWater {
	float x = 0;
	float y = 0;
	/** @brief Its radius now, the radius it is settling to, and how fast it is changing (it overshoots a little). */
	float r = 0;
	float want = 0;
	float swell = 0;
	/** @brief How long it has lain there and how long it lasts before it has dried, in milliseconds. */
	float age = 0;
	float life = 0;
	/** @brief Where it is being drawn to: its own place, or (Ghost) the water that is taking it in. */
	float toX = 0;
	float toY = 0;
	/** @brief Ghost: where it set off from and how big it was. */
	float fromX = 0;
	float fromY = 0;
	float fromR = 0;
	/** @brief Ghost: the run taking it in. Pearl, Thread: the run that left it. -1: none. */
	int8_t run = -1;
	LensKind kind = LensKind::Speck;
	/** @brief The pool it is part of: a number shared by the drops that touch each other (LensGather). */
	uint16_t pool = 0;
	/** @brief Left by water running over one of the game's panels: it lies on the panel and is drawn over it. */
	bool panel = false;
};

/**
 * @brief Water too heavy for the glass to hold, on its way down the screen. It is drawn as a few pieces along the way it
 * came (LensRunLobes), so it is round while it creeps and drawn out into a tail when it runs.
 */
struct LensRun {
	bool live = false;
	/** @brief Too little water left to go on: it slows to a stop and is a drop again. */
	bool stopping = false;
	float x = 0;
	float y = 0;
	float speed = 0;
	/** @brief How long it has been going, in seconds. */
	float age = 0;
	/** @brief Its water as a radius, and the radius it shows, which follows softly. */
	float r = 0;
	float shown = 0;
	float swell = 0;
	/** @brief How far it has come: where on the glass it is, for what holds it back and where it wanders. */
	float travelled = 0;
	uint32_t seed = 0;
	/** @brief How hard water below it draws it to one side, eased. */
	float pull = 0;
	/** @brief It goes in darts: how far until the glass next catches it, and for how many seconds more it is held. */
	float goLeft = 0;
	float holdLeft = 0;
	/** @brief How much of its radius it leaves in its track for each pixel it runs. */
	float loss = 0;
	/** @brief How far it goes before the next piece of its track is laid, and how many pieces until the next bead. */
	float toThread = 0;
	int toPearl = 0;
	/** @brief Where it has been, newest last, a point every so often: its tail lies along this. */
	static constexpr int PathSize = 48;
	std::array<float, PathSize> pathX {};
	std::array<float, PathSize> pathY {};
	int pathAt = 0;
	int pathCount = 0;
	float pathGap = 0;
	/**
	 * @brief The game's panels stand out of the glass (Curtis 2026-11-27): a run that comes down onto one's top edge
	 * gives its water to the line of water dammed there (LensLedge), and what spills over that runs down the panel's
	 * face (`panel`), from the edge's height (`ledge`).
	 */
	bool panel = false;
	float ledge = 0;
	/**
	 * @brief Run down to a panel's lower edge it hangs there a moment, a drop swelling under the edge, before it lets go
	 * and runs on down the glass (Curtis 2026-11-28): for hangLeft seconds more, from the edge's height `bottom`.
	 */
	bool hanging = false;
	bool hung = false;
	float hangLeft = 0;
	float bottom = 0;
	/** @brief The wet track it leaves on a panel's face: its number, how far until its next point, and that point's number. */
	uint16_t trail = 0;
	float toTrail = 0;
	uint32_t trailStep = 0;
};

/** @brief No more than this many pieces of water lie on the screen, and no more than this many run at once. */
constexpr size_t LensMostWater = 520;
constexpr int LensMostRunning = 4;

/**
 * @brief Water dammed along a panel's top edge (Curtis 2026-11-28: "research how water would actually look and behave").
 * Water running down a window onto a raised edge stops in the corner between the two. It doesn't sit there as a round
 * drop: a corner draws water along it (the way a crack in a sill does), so it creeps sideways into a thin line, low and
 * long, fattest where it came down. More water coming down the glass joins the same line. When there is more than the
 * corner can hold, it brims over at one spot and runs down the panel, and the next lot goes over at the same spot,
 * down the track already wet. A little is always left behind in the corner, and that dries slowly.
 */
struct LensLedge {
	bool live = false;
	/** @brief The middle of the water along the edge, and the edge's height, in the UI's pixels. */
	float x = 0;
	float y = 0;
	/** @brief How much water it holds (as a drop's radius, cubed) and how far it reaches either way along the edge now. */
	float volume = 0;
	float spread = 0;
	/** @brief How long it has lain there, in seconds, and how much it is quivering from water that has just come in. */
	float age = 0;
	float quiver = 0;
	/** @brief Where it went over last time: it goes over there again. */
	float spillX = 0;
	bool spilled = false;
	uint32_t seed = 0;
};
constexpr int LensMostLedges = 12;
std::array<LensLedge, LensMostLedges> LensLedges;

/**
 * @brief The wet track water leaves running down a panel. Wet stone and painted metal look darker (the water fills the
 * fine roughness that scattered light back, so more of it soaks in) and, while the film is fresh, glossy. A track is a
 * row of points; it dries from its edges in, the thin parts first, so it breaks into patches before it is gone.
 */
struct LensTrailPoint {
	float x = 0;
	float y = 0;
	/** @brief Its half width when laid, in the UI's pixels. */
	float w = 0;
	/** @brief How long it has lain there and how long until it has dried, in milliseconds. */
	float age = 0;
	float life = 0;
	/** @brief The track it belongs to, and which point of it this is (a point next to one gone is the end of a patch). */
	uint16_t trail = 0;
	uint32_t step = 0;
};
constexpr size_t LensMostTrail = 1400;
std::vector<LensTrailPoint> LensTrail;
uint16_t LensNextTrail = 1;

std::vector<LensWater> LensWaters;
std::array<LensRun, LensMostRunning> LensRuns;
/** @brief Milliseconds until the drops are next looked over for pools (LensGather). */
float LensGatherWait = 0;
/** @brief The water's own clock, in milliseconds (it starts again every minute). */
float LensClock = 0;
/** @brief The UI's size when the water was last drawn: it lands on what the screen shows. */
float LensWidth = 0;
float LensHeight = 0;
/**
 * @brief How much the storm puts on the screen, as a share of what the `lens` switch asks for: little in a drizzle, up
 * to lens_storm_high times as much in a downpour (Curtis 2026-11-21). It follows the storm's strength over a few
 * seconds, and holds while the rain is over, so the water left behind dries looking as it did.
 */
float LensStorm = 1;

/** @brief What LensStorm heads for in rain of this strength (0 to 1). */
float LensStormFor(float strength)
{
	const float low = std::clamp(atmosphere::Value("lens_storm_low", 0.35F), 0.F, 3.F);
	const float high = std::clamp(atmosphere::Value("lens_storm_high", 2.F), low, 3.F);
	const float s = std::clamp(strength, 0.F, 1.F);
	return low + (high - low) * s * std::sqrt(s);
}

/**
 * @brief Where the game's panels are (the UI's solid parts), in squares of LensPanelCell UI pixels: water doesn't land on
 * them, and running water stops at their upper edges (NoteUiPanels).
 */
constexpr int LensPanelCell = 4;
std::vector<uint8_t> LensPanels;
int LensPanelColumns = 0;
int LensPanelRows = 0;
/** @brief Water put on the screen now may lie on a panel: it was left there by water running over it. */
bool LensPutOnPanel = false;

bool LensOnPanel(float x, float y)
{
	if (LensPanels.empty() || x < 0 || y < 0)
		return false;
	const int column = static_cast<int>(x) / LensPanelCell;
	const int row = static_cast<int>(y) / LensPanelCell;
	if (column >= LensPanelColumns || row >= LensPanelRows)
		return false;
	return LensPanels[static_cast<size_t>(row) * LensPanelColumns + column] != 0;
}

/** @brief How much water (as a radius) the line dammed along a panel's top edge holds before it brims over and runs on. */
float LensSpill(float unit)
{
	return unit * 4.4F * std::clamp(atmosphere::Value("lens_ledge", 1.F), 0.F, 3.F);
}

/** @brief A panel stands at this point that is thick enough to hold water back (not a line of text or a thin frame). */
bool LensPanelHolds(float x, float y)
{
	return LensOnPanel(x, y) && LensOnPanel(x, y + LensPanelCell * 2) && LensOnPanel(x, y + LensPanelCell * 4);
}

/** @brief A panel's top edge runs through this point (give or take a square: panels' edges are carved, not ruled). */
bool LensLedgeAt(float x, float y)
{
	return !LensOnPanel(x, y - LensPanelCell * 1.5F) && (LensPanelHolds(x, y + LensPanelCell * 0.5F) || LensPanelHolds(x, y + LensPanelCell * 1.5F));
}

/** @brief How high the line of water dammed along an edge stands, in the UI's pixels: what it holds over how long it is. */
float LensLedgeHeight(const LensLedge &ledge, float unit)
{
	return std::clamp(std::sqrt(ledge.volume / (0.6F * std::max(ledge.spread, unit))), unit * 2.F, unit * 3.6F);
}

bool LensSits(LensKind kind)
{
	return kind != LensKind::Ghost && kind != LensKind::Thread;
}

/** @brief There is water on the screen. */
bool LensWet()
{
	if (!LensWaters.empty())
		return true;
	for (const LensRun &run : LensRuns) {
		if (run.live)
			return true;
	}
	for (const LensLedge &ledge : LensLedges) {
		if (ledge.live)
			return true;
	}
	return !LensTrail.empty();
}

void LensClear()
{
	LensWaters.clear();
	for (LensRun &run : LensRuns)
		run.live = false;
	for (LensLedge &ledge : LensLedges)
		ledge.live = false;
	LensTrail.clear();
}

/** @brief A rate a second made into how many this time, rounded at random (not scaled by the spells' Effect Intensity). */
int LensOccurrences(float perSecond, float ms)
{
	const float expected = std::max(perSecond, 0.F) * ms / 1000.F;
	int count = static_cast<int>(expected);
	if (Random(0, 1) < expected - static_cast<float>(count))
		count++;
	return count;
}

/** @brief A number from 0 to 1 that changes smoothly along `at`, a different way for every `seed`. */
float LensDrift(uint32_t seed, float at)
{
	const float whole = std::floor(at);
	const float t = at - whole;
	const auto knot = [seed](int32_t n) {
		uint32_t h = static_cast<uint32_t>(n) * 0x9E3779B1U ^ seed * 0x85EBCA77U;
		h ^= h >> 15;
		h *= 0x2C1B3C6DU;
		h ^= h >> 12;
		h *= 0x297A2D39U;
		h ^= h >> 15;
		return static_cast<float>(h & 0xFFFFFF) / 16777215.F;
	};
	const int32_t n = static_cast<int32_t>(whole);
	const float a = knot(n);
	const float b = knot(n + 1);
	return a + (b - a) * t * t * (3 - 2 * t);
}

/** @brief The UI's pixels a "unit" of water is, so the water looks the same at any window size. */
float LensUnit()
{
	return LensHeight / 520.F * std::clamp(atmosphere::Value("lens_size", 1.F), 0.3F, 3.F);
}

/** @brief Somewhere on the screen for a drop to land, mostly towards the edges: the hero in the middle stays clear. */
bool LensSpot(float &x, float &y)
{
	const float middle = std::clamp(atmosphere::Value("lens_middle", 0.15F), 0.F, 1.F);
	for (int tries = 0; tries < 6; tries++) {
		x = Random(0, LensWidth);
		y = Random(-0.02F * LensHeight, LensHeight);
		const float dx = (x - LensWidth / 2) / (LensWidth / 2);
		const float dy = (y - LensHeight / 2) / (LensHeight / 2);
		const float edge = SmoothStep(0.35F, 0.95F, std::sqrt(dx * dx + dy * dy));
		if (Random(0, 1) < middle + (1 - middle) * edge)
			return true;
	}
	return false;
}

/** @brief Two pieces' water in one: the radius of a piece holding both. */
float LensJoined(float a, float b)
{
	return std::pow(a * a * a + b * b * b, 1.F / 3);
}

/** @brief How long a piece takes to shrink away at the end of its life, in milliseconds. */
float LensDryTime(LensKind kind)
{
	switch (kind) {
	case LensKind::Speck:
		return 900;
	case LensKind::Pearl:
		return 1300;
	default:
		return 1700;
	}
}

/** @brief A new piece of water as it is, with no landing: where there is no room for it, nothing. */
LensWater *LensPut(float x, float y, float r, float life, LensKind kind)
{
	if (LensWaters.size() >= LensMostWater)
		return nullptr;
	// (Rain doesn't land on the panels: only water running over one is left on it.)
	if (!LensPutOnPanel && LensOnPanel(x, y))
		return nullptr;
	LensWater piece;
	piece.panel = LensPutOnPanel;
	piece.x = piece.toX = x;
	piece.y = piece.toY = y;
	piece.r = piece.want = r;
	piece.life = life;
	piece.kind = kind;
	LensWaters.push_back(piece);
	return &LensWaters.back();
}

/** @brief Turns a piece into water on its way into another: to a run (its head moves), or to the spot given. */
void LensDrawIn(LensWater &piece, float toX, float toY, int run, float ms)
{
	piece.fromX = piece.x;
	piece.fromY = piece.y;
	piece.fromR = piece.r;
	piece.toX = toX;
	piece.toY = toY;
	piece.run = static_cast<int8_t>(run);
	piece.kind = LensKind::Ghost;
	piece.age = 0;
	piece.life = ms;
}

/**
 * @brief A raindrop lands. On dry glass it is a drop of its own, which spreads from where it hit. On water it joins it:
 * a small drop on a big one is drawn into it, and two of a size stay two lobes of one pool, drawn a little together.
 */
void LensLand(float x, float y, float r, float life, float unit)
{
	if (LensOnPanel(x, y))
		return;
	// The biggest piece of water it touches.
	int onto = -1;
	float ontoFar = 0;
	int lobes = 0;
	for (size_t i = 0; i < LensWaters.size(); i++) {
		const LensWater &other = LensWaters[i];
		if (!LensSits(other.kind))
			continue;
		const float dx = other.x - x;
		const float dy = other.y - y;
		const float reach = (other.want + r) * 1.05F;
		const float far2 = dx * dx + dy * dy;
		if (far2 >= reach * reach)
			continue;
		lobes++;
		if (onto < 0 || other.want > LensWaters[onto].want) {
			onto = static_cast<int>(i);
			ontoFar = std::sqrt(far2);
		}
	}
	const LensKind kind = r < unit * 2.75F ? LensKind::Speck : LensKind::Drop;
	if (onto < 0) {
		if (LensWater *piece = LensPut(x, y, r, life, kind))
			piece->r = r * 0.45F;
		return;
	}
	const float mine = r * r * r;
	{
		LensWater &big = LensWaters[onto];
		const float its = big.want * big.want * big.want;
		if (r < big.want * 0.6F || ontoFar < big.want * 0.5F || lobes >= 4 || LensWaters.size() + 2 >= LensMostWater) {
			// Its water goes into the bigger one, which leans towards where it came in and quivers.
			big.want = LensJoined(big.want, r);
			big.toX += (x - big.toX) * mine / (its + mine);
			big.toY += (y - big.toY) * mine / (its + mine);
			big.swell += unit * 16 * std::min(r / big.want, 1.F);
			// Fresh water: it lasts as long as the newer of the two would.
			big.life = big.age + std::max(big.life - big.age, life);
			if (big.kind == LensKind::Speck && big.want >= unit * 2.75F)
				big.kind = LensKind::Drop;
			const float toX = big.toX;
			const float toY = big.toY;
			// Where it hit shows for a moment as a bump on the edge, drawn in.
			if (ontoFar > big.want * 0.5F) {
				if (LensWater *piece = LensPut(x, y, r * 0.85F, life, kind))
					LensDrawIn(*piece, toX, toY, -1, 210);
			}
			return;
		}
	}
	// Two of a size: both are drawn a little towards each other, the lighter one further.
	LensWater *piece = LensPut(x, y, r, life, LensKind::Drop);
	if (piece == nullptr)
		return;
	piece->r = r * 0.45F;
	LensWater &big = LensWaters[onto];
	const float its = big.want * big.want * big.want;
	const float share = mine / (its + mine);
	const float gather = 0.3F;
	piece->toX = x + (big.toX - x) * gather * (1 - share);
	piece->toY = y + (big.toY - y) * gather * (1 - share);
	big.toX += (x - big.toX) * gather * share;
	big.toY += (y - big.toY) * gather * share;
	big.swell += unit * 8 * share;
	big.life = big.age + std::max(big.life - big.age, life);
	if (big.kind == LensKind::Speck)
		big.kind = LensKind::Drop;
}

/** @brief The point `distance` back along the way a run has come. */
void LensRunBehind(const LensRun &run, float distance, float &x, float &y)
{
	float px = run.x;
	float py = run.y;
	distance = std::min(distance, run.travelled);
	for (int n = 0; n < run.pathCount && distance > 0; n++) {
		const int at = (run.pathAt - 1 - n + LensRun::PathSize * 2) % LensRun::PathSize;
		const float dx = run.pathX[at] - px;
		const float dy = run.pathY[at] - py;
		const float length = std::sqrt(dx * dx + dy * dy);
		if (length >= distance) {
			x = px + dx * distance / length;
			y = py + dy * distance / length;
			return;
		}
		distance -= length;
		px = run.pathX[at];
		py = run.pathY[at];
	}
	x = px;
	y = py - std::max(distance, 0.F);
}

struct LensLobe {
	float x;
	float y;
	float r;
};

/** @brief How far a run is drawn out behind itself: hardly at all while it creeps, into a long tail at speed. */
float LensRunStretch(const LensRun &run, float unit)
{
	return 0.45F + 0.8F * SmoothStep(0, unit * 130, run.speed);
}

/** @brief The pieces a run is made of this moment: its head, and three smaller ones behind it along the way it came. */
void LensRunLobes(const LensRun &run, float unit, std::array<LensLobe, 4> &lobes)
{
	constexpr std::array<float, 3> Behind { 0.62F, 1.2F, 1.74F };
	constexpr std::array<float, 3> Size { 0.8F, 0.58F, 0.38F };
	const float stretch = LensRunStretch(run, unit);
	// (Drawn out, the same water is narrower.)
	const float r = run.shown * (1 - 0.14F * (stretch - 0.45F));
	lobes[0] = { run.x, run.y, r };
	for (size_t k = 0; k < 3; k++) {
		lobes[k + 1].r = r * Size[k];
		LensRunBehind(run, r * stretch * Behind[k], lobes[k + 1].x, lobes[k + 1].y);
	}
}

/** @brief A pool has grown too heavy for the glass: it lets go, as a run that starts at its biggest drop and takes the rest with it. */
void LensStartRun(size_t biggest, uint16_t pool)
{
	int slot = -1;
	for (int i = 0; i < LensMostRunning; i++) {
		if (!LensRuns[i].live) {
			slot = i;
			break;
		}
	}
	if (slot < 0)
		return;
	LensRun &run = LensRuns[slot];
	run = {};
	run.live = true;
	run.x = LensWaters[biggest].x;
	run.y = LensWaters[biggest].y;
	// (It starts as that drop. The rest of the pool's water is its own once it has been drawn in: LensStep.)
	run.shown = LensWaters[biggest].r;
	run.r = LensWaters[biggest].want;
	run.seed = NextRandom();
	run.toPearl = static_cast<int>(Random(2, 5.99F));
	run.goLeft = LensUnit() * Random(30, 150);
	run.loss = Random(0.006F, 0.014F);
	for (size_t i = 0; i < LensWaters.size(); i++) {
		LensWater &piece = LensWaters[i];
		if (i != biggest && piece.pool == pool && (piece.kind == LensKind::Drop || piece.kind == LensKind::Pearl))
			LensDrawIn(piece, run.x, run.y, slot, Random(260, 520));
	}
	LensWaters[biggest] = LensWaters.back();
	LensWaters.pop_back();
}

/** @brief Water comes down the glass onto a panel's top edge at x, the edge at height y: it joins the line of water dammed there, or starts one. */
void LensFeedLedge(float x, float y, float volume, float unit)
{
	LensLedge *into = nullptr;
	for (LensLedge &ledge : LensLedges) {
		if (ledge.live && std::abs(ledge.y - y) < LensPanelCell * 1.5F && std::abs(ledge.x - x) < ledge.spread + unit * 5) {
			into = &ledge;
			break;
		}
	}
	if (into == nullptr) {
		for (LensLedge &ledge : LensLedges) {
			if (!ledge.live) {
				into = &ledge;
				break;
			}
		}
		// (No room for another: it is lost, as a drop would be among so many.)
		if (into == nullptr)
			return;
		*into = {};
		into->live = true;
		into->x = x;
		into->y = y;
		into->spread = unit * 1.2F;
		into->seed = NextRandom();
	}
	// It leans towards where the new water came in, and quivers.
	const float share = volume / std::max(into->volume + volume, 0.0001F);
	into->x += (x - into->x) * share * 0.5F;
	into->volume += volume;
	into->quiver = std::min(into->quiver + 0.3F + share * 1.2F, 1.5F);
}

/**
 * @brief Looks the drops over, a few times a second: which touch and so are one pool; which lie so far inside another
 * that they are one drop; and which pool has grown too heavy to stay where it is. A heavy pool sags a while first.
 */
void LensGather(float unit, float runs, bool raining)
{
	// Water lying on the glass just above a panel, touching its top edge, is drawn into the corner and joins the line
	// of water there: a drop doesn't sit on an edge like a ball on a shelf.
	for (LensWater &piece : LensWaters) {
		if (piece.panel || !LensSits(piece.kind) || piece.kind == LensKind::Thread || piece.r < unit * 1.4F || LensOnPanel(piece.x, piece.y))
			continue;
		const float foot = piece.y + piece.r * 1.05F;
		if (!LensPanelHolds(piece.x, foot))
			continue;
		float top = std::floor(piece.y / LensPanelCell) * LensPanelCell;
		while (top < foot && !LensOnPanel(piece.x, top + LensPanelCell * 0.5F))
			top += LensPanelCell;
		if (!LensLedgeAt(piece.x, top))
			continue;
		LensFeedLedge(piece.x, top, piece.want * piece.want * piece.want, unit);
		LensDrawIn(piece, piece.x, top - piece.r * 0.3F, -1, Random(160, 320));
	}
	static std::vector<uint16_t> drops;
	static std::vector<uint16_t> parent;
	drops.clear();
	for (size_t i = 0; i < LensWaters.size(); i++) {
		LensWaters[i].pool = 0;
		if (LensWaters[i].kind == LensKind::Drop || LensWaters[i].kind == LensKind::Pearl)
			drops.push_back(static_cast<uint16_t>(i));
	}
	const size_t count = drops.size();
	parent.resize(count);
	for (size_t i = 0; i < count; i++)
		parent[i] = static_cast<uint16_t>(i);
	const auto find = [&](size_t i) {
		while (parent[i] != i) {
			parent[i] = parent[parent[i]];
			i = parent[i];
		}
		return i;
	};
	for (size_t i = 0; i < count; i++) {
		for (size_t j = i + 1; j < count; j++) {
			LensWater &a = LensWaters[drops[i]];
			LensWater &b = LensWaters[drops[j]];
			if (a.kind == LensKind::Ghost || b.kind == LensKind::Ghost)
				continue;
			const float dx = a.x - b.x;
			const float dy = a.y - b.y;
			const float reach = (a.r + b.r) * 1.08F;
			const float far2 = dx * dx + dy * dy;
			if (far2 >= reach * reach)
				continue;
			LensWater &big = a.want >= b.want ? a : b;
			LensWater &small = a.want >= b.want ? b : a;
			if (far2 < big.r * big.r * 0.2F) {
				// One lies all but inside the other: they are one drop.
				big.want = LensJoined(big.want, small.want);
				big.life = big.age + std::max(big.life - big.age, small.life - small.age);
				LensDrawIn(small, big.toX, big.toY, -1, 240);
				continue;
			}
			parent[find(i)] = static_cast<uint16_t>(find(j));
		}
	}
	// Each pool: how much water it holds and which is its biggest drop.
	static std::vector<float> volume;
	static std::vector<uint16_t> biggest;
	volume.assign(count, 0.F);
	biggest.assign(count, 0xFFFF);
	for (size_t i = 0; i < count; i++) {
		LensWater &piece = LensWaters[drops[i]];
		if (piece.kind == LensKind::Ghost)
			continue;
		const size_t root = find(i);
		piece.pool = static_cast<uint16_t>(root + 1);
		volume[root] += piece.want * piece.want * piece.want;
		if (biggest[root] == 0xFFFF || piece.want > LensWaters[biggest[root]].want)
			biggest[root] = drops[i];
	}
	int running = 0;
	for (const LensRun &run : LensRuns)
		running += run.live ? 1 : 0;
	const float runMin = unit * 5.8F;
	constexpr size_t None = std::numeric_limits<size_t>::max();
	size_t start = None;
	uint16_t startPool = 0;
	for (size_t root = 0; root < count; root++) {
		if (biggest[root] == 0xFFFF)
			continue;
		const float heavy = std::pow(volume[root], 1.F / 3) / runMin;
		if (heavy < 0.75F)
			continue;
		// Water that is nearly too heavy creeps: the whole pool sags down the glass.
		const float sag = unit * 0.11F * std::min(heavy - 0.6F, 1.F) * runs;
		for (size_t i = 0; i < count; i++) {
			LensWater &piece = LensWaters[drops[i]];
			// (A pool resting on a panel's edge sags no further: the panel holds it.)
			if (piece.pool == root + 1 && (piece.panel || !LensOnPanel(piece.x, piece.toY + sag + piece.r * 0.3F)))
				piece.toY += sag;
		}
		// (Only rain sets it off: once the rain is over, or left behind, the water that hasn't let go by now dries where it is.)
		if (raining && heavy >= 1 && start == None && running < LensMostRunning && Random(0, 1) < 0.12F * 0.5F * runs * (heavy - 0.6F)) {
			start = biggest[root];
			startPool = static_cast<uint16_t>(root + 1);
		}
	}
	if (start != None)
		LensStartRun(start, startPool);
}

/** @brief A run is over. Water still on its way into it goes on to where the run last was. */
void LensEndRun(LensRun &run, int slot)
{
	run.live = false;
	for (LensWater &piece : LensWaters) {
		if (piece.kind == LensKind::Ghost && piece.run == slot)
			piece.run = -1;
	}
}

/** @brief One run, a moment on. */
void LensAdvanceRun(LensRun &run, int slot, float dt, float unit, float drying, float wind)
{
	run.age += dt;
	// Water runs down glass in darts: it goes a stretch, quicker and slower as the glass lets it, then is caught and
	// all but stands for a moment (longer the lighter it is) before its weight pulls it free again. Down a panel's face,
	// which is rougher than glass, it goes slower and is caught more often.
	const bool onFace = run.panel && LensOnPanel(run.x, run.y);
	const float fastest = unit * (70 + 22 * run.r / unit) * (onFace ? 0.55F : 1.F);
	const float ease = LensDrift(run.seed, run.travelled / (unit * 30));
	float target = fastest * (0.55F + 0.45F * ease);
	if (run.holdLeft > 0) {
		run.holdLeft -= dt;
		target = fastest * 0.04F;
		if (run.holdLeft <= 0)
			run.goLeft = unit * (onFace ? Random(15, 70) : Random(25, 150));
	} else if (run.goLeft <= 0) {
		run.holdLeft = Random(0.12F, 0.5F) * std::clamp(unit * 6 / std::max(run.r, unit), 0.7F, 1.7F);
	}
	if (run.stopping)
		target = 0;
	// Hanging from a panel's lower edge, the drop only sags, slowly, until it lets go.
	if (run.hanging)
		target = unit * 1.2F;
	run.speed += (target - run.speed) * (1 - std::exp(-dt / (target > run.speed ? 0.24F : 0.1F)));

	// It wanders, leans with the wind, and is drawn towards water lying a little below it. Down a panel it is drawn
	// most of all to the track earlier water left: water runs where the surface is already wet.
	float pull = 0;
	for (const LensWater &other : LensWaters) {
		if (!LensSits(other.kind) || other.kind == LensKind::Speck || other.panel != run.panel)
			continue;
		const float dy = other.y - run.y;
		if (dy < run.shown * 0.3F || dy > unit * 16)
			continue;
		const float dx = other.x - run.x;
		if (std::abs(dx) > unit * 9)
			continue;
		const float far2 = dx * dx + dy * dy + 0.01F;
		pull += dx / std::sqrt(far2) * other.r * other.r / (far2 + unit * unit * 4);
	}
	if (onFace) {
		for (const LensTrailPoint &point : LensTrail) {
			if (point.trail == run.trail)
				continue;
			const float dy = point.y - run.y;
			if (dy < run.shown * 0.2F || dy > unit * 14)
				continue;
			const float dx = point.x - run.x;
			if (std::abs(dx) > unit * 8)
				continue;
			const float t = point.age / point.life;
			const float w = point.w * (1 - t * t);
			const float far2 = dx * dx + dy * dy + 0.01F;
			pull += 0.35F * dx / std::sqrt(far2) * w * w / (far2 + unit * unit * 4);
		}
	}
	run.pull += (std::clamp(pull * 1.3F, -0.6F, 0.6F) - run.pull) * (1 - std::exp(-dt / 0.2F));
	const float wander = (LensDrift(run.seed ^ 0x5BD1E995U, run.travelled / (unit * (onFace ? 28 : 36))) - 0.5F) * (onFace ? 0.5F : 0.6F);
	const float heading = run.hanging ? 0.F : std::clamp(wander + wind * 0.08F + run.pull, -0.9F, 0.9F);
	float moved = run.speed * dt;
	// The game's panels stand out of the glass. Water running down onto one's upper edge is stopped in the corner and
	// joins the line of water dammed there (LensLedge), which spills over down the panel's face once it holds enough.
	if (!run.panel && moved > 0) {
		// (Its front may be over the edge already: a pool that let go while resting on it. Water whose middle is under
		// a panel, which opened over it, runs on out of sight.)
		const float front = run.y + run.shown * 0.9F;
		const float nextX = run.x + std::sin(heading) * moved;
		const float next = front + std::cos(heading) * moved;
		if (!LensOnPanel(run.x, run.y) && !LensOnPanel(nextX, run.y) && LensPanelHolds(nextX, next)) {
			float top = std::floor(run.y / LensPanelCell) * LensPanelCell;
			while (top < next && !LensOnPanel(nextX, top + LensPanelCell * 0.5F))
				top += LensPanelCell;
			run.ledge = top;
			run.hung = false;
			if (run.r >= LensSpill(unit) * 1.15F) {
				// Heavy and quick enough to go straight over, slowed by the edge.
				run.panel = true;
				run.speed *= 0.45F;
			} else {
				LensFeedLedge(nextX, top, run.r * run.r * run.r, unit);
				// Its tail is drawn into the corner after it.
				std::array<LensLobe, 4> tail;
				LensRunLobes(run, unit, tail);
				LensEndRun(run, slot);
				for (size_t k = 1; k < tail.size(); k++) {
					if (LensWater *piece = LensPut(tail[k].x, tail[k].y, tail[k].r, 400, LensKind::Drop))
						LensDrawIn(*piece, nextX, top - run.shown * 0.4F, -1, 200 + 60 * static_cast<float>(k));
				}
				return;
			}
		}
	} else if (run.panel && !run.hanging && !run.hung && LensOnPanel(run.x, run.y - LensPanelCell) && !LensOnPanel(run.x, run.y + run.shown * 0.3F) && !LensOnPanel(run.x, run.y + run.shown * 0.3F + LensPanelCell * 1.5F)) {
		// Down at the panel's lower edge. Water doesn't just drop off an edge: it wraps round it and hangs there as a
		// drop that swells with the water behind it, sags, and lets go.
		float bottom = std::floor(run.y / LensPanelCell) * LensPanelCell;
		for (int n = 0; n < 6 && LensOnPanel(run.x, bottom + LensPanelCell * 0.5F); n++)
			bottom += LensPanelCell;
		run.hanging = true;
		run.hung = true;
		run.bottom = bottom;
		run.hangLeft = Random(0.5F, 1.6F) * std::clamp(unit * 5 / std::max(run.r, unit), 0.6F, 1.6F);
		run.speed = std::min(run.speed, unit * 3);
	} else if (run.hanging) {
		run.hangLeft -= dt;
		if (run.hangLeft <= 0) {
			// It lets go and runs on down the glass, leaving a little of itself hanging at the edge.
			run.hanging = false;
			run.panel = false;
			run.speed = unit * 30;
			run.holdLeft = 0;
			run.goLeft = unit * Random(40, 120);
			const float left = run.r * 0.3F;
			run.r = std::cbrt(std::max(run.r * run.r * run.r - left * left * left, 0.F));
			if (LensWater *piece = LensPut(run.x, run.bottom + left * 0.5F, left, Random(4000, 9000), LensKind::Pearl))
				piece->run = static_cast<int8_t>(slot);
		}
	} else if (run.panel && run.y > run.ledge + run.shown * 2 && !LensOnPanel(run.x, run.y) && !LensOnPanel(run.x, run.y - LensPanelCell)) {
		// Off the panel (closed under it, or past a thin edge), back onto the glass.
		run.panel = false;
	}
	run.x += std::sin(heading) * moved;
	run.y += std::cos(heading) * moved;
	run.travelled += moved;
	run.goLeft -= moved;
	run.pathGap += moved;
	if (run.pathGap >= unit * 0.7F) {
		run.pathGap = 0;
		run.pathX[run.pathAt] = run.x;
		run.pathY[run.pathAt] = run.y;
		run.pathAt = (run.pathAt + 1) % LensRun::PathSize;
		run.pathCount = std::min(run.pathCount + 1, LensRun::PathSize);
	}
	// Its water goes into the track it leaves (and out of the rain's reach, in the dungeon, it dries up as it goes).
	run.r = std::max(run.r - moved * run.loss - unit * 3 * std::max(drying - 2, 0.F) * dt, 0.F);
	// The radius it shows follows its water softly, with a quiver when it has just taken some in.
	run.swell += ((run.r - run.shown) * 2600 - run.swell * 62) * dt;
	run.shown = std::max(run.shown + run.swell * dt, 0.F);

	// It takes in the water it touches, which sends it on faster.
	std::array<LensLobe, 4> lobes;
	LensRunLobes(run, unit, lobes);
	for (LensWater &other : LensWaters) {
		if (!LensSits(other.kind))
			continue;
		if (other.kind == LensKind::Pearl && other.run == slot && other.age < 2500)
			continue;
		// (Water on the glass under a panel is out of reach of water on the panel's face.)
		if (onFace && !other.panel && LensOnPanel(other.x, other.y))
			continue;
		for (size_t k = 0; k < lobes.size(); k++) {
			const float dx = other.x - lobes[k].x;
			const float dy = other.y - lobes[k].y;
			const float reach = (lobes[k].r + other.r) * (k == 0 ? 0.86F : 0.7F);
			if (dx * dx + dy * dy >= reach * reach)
				continue;
			run.speed += unit * 22 * std::min(other.r / std::max(run.r, 0.01F), 1.F);
			// (Water enough frees it.)
			if (other.r > run.r * 0.35F)
				run.holdLeft = std::min(run.holdLeft, 0.05F);
			LensDrawIn(other, run.x, run.y, slot, 150 + 14 * other.r / unit);
			break;
		}
	}

	// The track: a thin line of water laid where its tail ends. It doesn't last: each bit of it thins in its own time,
	// so the line narrows, breaks into a row of beads of all sizes, and those dry one by one, a few of them slowly.
	// Down a panel's face the track is the wet stone it leaves (LensTrail), with only a bead here and there.
	run.toThread -= moved;
	if (run.toThread <= 0 && run.speed > unit * 5) {
		const float thick = std::max(lobes[0].r * 0.26F, unit * 0.9F);
		float x;
		float y;
		LensRunBehind(run, lobes[0].r * LensRunStretch(run, unit) * 2.05F, x, y);
		run.toThread = thick * Random(1.2F, 1.75F);
		run.toPearl--;
		LensWater *piece = nullptr;
		LensPutOnPanel = run.panel && LensOnPanel(x, y);
		if (LensPutOnPanel && run.toPearl > 0) {
			// (No film on the face: the wet track is it.)
		} else if (LensPutOnPanel) {
			run.toPearl = static_cast<int>(Random(6, 14.99F));
			piece = LensPut(x + Random(-0.3F, 0.3F) * thick, y, thick * Random(0.6F, 1.2F), Random(2500, 6000), LensKind::Pearl);
		} else if (run.toPearl <= 0) {
			// (No two alike, and no even row of them: some close together, then a long gap.)
			run.toPearl = static_cast<int>(Random(2, 7.99F)) + (Random(0, 1) < 0.3F ? 6 : 0);
			const float size = Random(0, 1);
			piece = LensPut(x + Random(-0.3F, 0.3F) * thick, y, thick * (0.7F + 0.9F * size * size * size), Random(1200, 2600) + 3600 * size * size, LensKind::Pearl);
		} else {
			piece = LensPut(x + Random(-0.12F, 0.12F) * thick, y, thick * Random(0.8F, 1.1F), Random(380, 1300), LensKind::Thread);
		}
		LensPutOnPanel = false;
		if (piece != nullptr)
			piece->run = static_cast<int8_t>(slot);
	}
	if (onFace && moved > 0) {
		if (run.trail == 0) {
			run.trail = LensNextTrail;
			LensNextTrail = LensNextTrail == 0xFFFF ? 1 : LensNextTrail + 1;
			run.trailStep = 0;
		}
		run.toTrail -= moved;
		if (run.toTrail <= 0) {
			run.toTrail = unit * 1.1F;
			if (LensTrail.size() >= LensMostTrail)
				LensTrail.erase(LensTrail.begin());
			// It is wider where the water stalled and narrower where it ran, and the narrow parts dry first.
			const float even = LensDrift(run.seed ^ run.trail, static_cast<float>(run.trailStep) * 0.13F);
			LensTrailPoint point;
			point.x = run.x;
			point.y = run.y - run.shown * 0.2F;
			point.w = std::max(run.shown * 0.75F, unit * 1.6F) * (0.8F + 0.4F * even) * (run.speed < unit * 10 ? 1.15F : 1.F);
			point.life = Random(15000, 24000) * (0.55F + 0.45F * even);
			point.trail = run.trail;
			point.step = run.trailStep++;
			LensTrail.push_back(point);
		}
	} else if (!run.panel) {
		run.trail = 0;
	}

	if (!run.stopping && run.age > 0.8F && run.r < unit * 2.6F)
		run.stopping = true;
	if (run.stopping && run.speed < unit * 2.5F) {
		// Too little water left to go on: it stays where it stopped, a drop again, and takes its tail in.
		LensEndRun(run, slot);
		LensPutOnPanel = run.panel && LensOnPanel(run.x, run.y);
		const float x = run.x;
		const float y = run.y;
		for (size_t k = 1; k < lobes.size(); k++) {
			if (LensWater *piece = LensPut(lobes[k].x, lobes[k].y, lobes[k].r, 400, LensKind::Drop))
				LensDrawIn(*piece, x, y, -1, 260);
		}
		LensPut(x, y, lobes[0].r, Random(2500, 5000) + LensDryTime(LensKind::Drop), LensKind::Drop);
		LensPutOnPanel = false;
	} else if (run.y - run.shown * 3.2F > LensHeight) {
		LensEndRun(run, slot);
	}
}

/**
 * @brief The lines of water dammed along the panels' top edges, a moment on: drawn out along the edge, brimming over
 * where they hold too much, drying slowly, and let go down the glass when the panel under them closes.
 */
void LensStepLedges(float dt, float unit, float drying, bool raining)
{
	const float spill = LensSpill(unit);
	for (LensLedge &ledge : LensLedges) {
		if (!ledge.live)
			continue;
		ledge.age += dt;
		ledge.quiver *= std::exp(-dt / 0.4F);
		float size = std::cbrt(ledge.volume);
		if (!LensLedgeAt(ledge.x, ledge.y)) {
			// The panel under it has gone: what it held is a drop on the glass again, and runs if it is heavy enough.
			ledge.live = false;
			if (size > unit * 0.8F) {
				if (LensWater *piece = LensPut(ledge.x, ledge.y - size * 0.5F, size, Random(5000, 9000), LensKind::Drop))
					piece->r = size * 0.8F;
			}
			continue;
		}
		// It dries: slowly in the rain, quicker after it, quickest out of the rain's reach.
		size -= dt * unit * (raining ? 0.035F : 0.1F) * drying;
		if (size < unit * 0.6F) {
			ledge.live = false;
			continue;
		}
		ledge.volume = size * size * size;
		// The corner draws it out along the edge, quickly at first and then hardly at all, as far as its water reaches.
		const float reach = unit * 1.5F + size * 1.4F * std::min(std::sqrt(ledge.age / 2.5F) + 0.3F, 1.F);
		ledge.spread += (reach - ledge.spread) * (1 - std::exp(-dt / (reach > ledge.spread ? 0.5F : 3.F)));
		// No further than the edge goes: where it ends (the panel's corner, or a notch in its edge) the water stops.
		float left = ledge.x;
		float right = ledge.x;
		const float step = LensPanelCell * 0.5F;
		while (ledge.x - left < ledge.spread + step && LensLedgeAt(left - step, ledge.y))
			left -= step;
		while (right - ledge.x < ledge.spread + step && LensLedgeAt(right + step, ledge.y))
			right += step;
		if (right - left < ledge.spread * 2) {
			ledge.spread = std::max((right - left) * 0.5F, unit);
			ledge.x = (left + right) * 0.5F;
		} else {
			ledge.x = std::clamp(ledge.x, left + ledge.spread, right - ledge.spread);
		}
		// Too much for the corner to hold: it brims over at one spot (where it went over before, down the wet track),
		// and most of it goes down the panel's face. (Only while there is a run free to carry it: it waits otherwise.)
		if (size < spill)
			continue;
		int slot = -1;
		for (int i = 0; i < LensMostRunning; i++) {
			if (!LensRuns[i].live) {
				slot = i;
				break;
			}
		}
		if (slot < 0)
			continue;
		if (!ledge.spilled || std::abs(ledge.spillX - ledge.x) > ledge.spread * 0.8F)
			ledge.spillX = ledge.x + ledge.spread * Random(-0.35F, 0.35F);
		ledge.spilled = true;
		const float goes = ledge.volume * Random(0.6F, 0.75F);
		ledge.volume -= goes;
		ledge.quiver = 1;
		LensRun &run = LensRuns[slot];
		run = {};
		run.live = true;
		run.panel = true;
		run.ledge = ledge.y;
		run.r = std::cbrt(goes);
		run.shown = run.r * 0.55F;
		run.x = ledge.spillX;
		run.y = ledge.y + run.shown * 0.3F;
		run.speed = unit * 6;
		run.seed = NextRandom();
		run.toPearl = static_cast<int>(Random(6, 14.99F));
		run.goLeft = unit * Random(20, 60);
		run.loss = Random(0.008F, 0.016F);
	}
	// Two lines grown into each other are one.
	for (int a = 0; a < LensMostLedges; a++) {
		for (int b = a + 1; b < LensMostLedges; b++) {
			LensLedge &one = LensLedges[a];
			LensLedge &two = LensLedges[b];
			if (!one.live || !two.live || std::abs(one.y - two.y) >= LensPanelCell * 1.5F || std::abs(one.x - two.x) >= one.spread + two.spread)
				continue;
			LensLedge &keep = one.volume >= two.volume ? one : two;
			LensLedge &gone = one.volume >= two.volume ? two : one;
			const float share = gone.volume / (keep.volume + gone.volume);
			const float from = std::min(keep.x - keep.spread, gone.x - gone.spread);
			const float to = std::max(keep.x + keep.spread, gone.x + gone.spread);
			keep.x += (gone.x - keep.x) * share;
			keep.spread = std::max(keep.spread, (to - from) * 0.45F);
			keep.volume += gone.volume;
			keep.quiver = std::min(keep.quiver + 0.5F, 1.5F);
			gone.live = false;
		}
	}
}

/** @brief The wet tracks down the panels dry, the faster out of the rain. A point dried is gone, which breaks its track there. */
void LensStepTrail(float ms, float drying)
{
	for (LensTrailPoint &point : LensTrail)
		point.age += ms * drying;
	LensTrail.erase(std::remove_if(LensTrail.begin(), LensTrail.end(), [](const LensTrailPoint &point) { return point.age >= point.life; }), LensTrail.end());
}

/** @brief All the water, a moment on. */
void LensStep(float ms, float unit, float drying, float wind)
{
	const float dt = ms / 1000.F;
	for (int slot = 0; slot < LensMostRunning; slot++) {
		if (LensRuns[slot].live)
			LensAdvanceRun(LensRuns[slot], slot, dt, unit, drying, wind);
	}
	// (The screen dries no faster than its own pace only while it rains.)
	LensStepLedges(dt, unit, drying, drying <= 1);
	LensStepTrail(ms, drying);
	const float settle = 1 - std::exp(-dt / 0.085F);
	const bool thin = std::floor((LensClock + ms) / 50) != std::floor(LensClock / 50);
	LensClock = std::fmod(LensClock + ms, 60000.F);
	for (size_t i = 0; i < LensWaters.size();) {
		LensWater &piece = LensWaters[i];
		bool gone = false;
		if (piece.kind == LensKind::Ghost) {
			piece.age += ms;
			const float t = std::min(piece.age / piece.life, 1.F);
			if (piece.run >= 0 && LensRuns[piece.run].live) {
				piece.toX = LensRuns[piece.run].x;
				piece.toY = LensRuns[piece.run].y;
			}
			const float ease = t * t * (3 - 2 * t);
			piece.x = piece.fromX + (piece.toX - piece.fromX) * ease;
			piece.y = piece.fromY + (piece.toY - piece.fromY) * ease;
			piece.r = piece.fromR * (1 - t * t);
			gone = t >= 1;
			// Drawn into a run, its water is the run's.
			if (gone && piece.run >= 0 && LensRuns[piece.run].live)
				LensRuns[piece.run].r = LensJoined(LensRuns[piece.run].r, piece.fromR);
		} else if (piece.kind == LensKind::Thread) {
			piece.age += ms;
			const float t = std::min(piece.age / piece.life, 1.F);
			// (All of a track thins at the same moments, twenty times a second: the sheet then has it to work out again
			// only that often.)
			if (thin || t >= 1)
				piece.r = piece.want * (1 - t * std::sqrt(t));
			gone = t >= 1;
		} else {
			piece.age += ms * drying;
			// Drying, it shrinks away: slowly at first, then quickly, as a drop does.
			const float left = piece.life - piece.age;
			const float dry = LensDryTime(piece.kind);
			const float target = left >= dry ? piece.want : piece.want * std::sqrt(std::max(left / dry, 0.F));
			if (std::abs(target - piece.r) < 0.02F && std::abs(piece.swell) < unit * 0.6F) {
				piece.r = target;
				piece.swell = 0;
			} else {
				piece.swell += ((target - piece.r) * 3200 - piece.swell * 68) * dt;
				piece.r = std::max(piece.r + piece.swell * dt, 0.F);
			}
			const float dx = piece.toX - piece.x;
			const float dy = piece.toY - piece.y;
			if (!piece.panel && LensOnPanel(piece.x + dx * settle, piece.y + dy * settle)) {
				// (Water on the glass that would be drawn onto a panel stops at its edge.)
				piece.toX = piece.x;
				piece.toY = piece.y;
			} else if (dx * dx + dy * dy < 0.0004F) {
				piece.x = piece.toX;
				piece.y = piece.toY;
			} else {
				piece.x += dx * settle;
				piece.y += dy * settle;
			}
			gone = left <= 0 || piece.y - piece.r > LensHeight + unit * 4;
		}
		if (gone) {
			LensWaters[i] = LensWaters.back();
			LensWaters.pop_back();
		} else {
			i++;
		}
	}
}

/**
 * @brief Rain lands on the screen while it rains in town and gathers as water does on a window. Most of it is droplets
 * too light to move, which sit and dry. Drops grow by what lands on them and beside them, so here and there a pool
 * builds up; one grown too heavy for the glass sags, lets go and runs down, slow where the glass grips and quick where
 * it doesn't, taking in the water in its way and leaving a thin track that breaks into beads.
 */
void AdvanceLens(float ms)
{
	const weather::State &w = weather::Current();
	const float setting = std::min(atmosphere::Strength(atmosphere::Knob::Lens), 3.F);
	if (setting <= 0 || LensWidth <= 0 || LensHeight <= 0) {
		LensClear();
		return;
	}
	const float unit = LensUnit();
	// (More than twenty times the usual is a slip in the table, and would only keep the game busy.)
	const float runs = std::clamp(atmosphere::Value("lens_runs", 1.F), 0.F, 20.F);
	const bool raining = w.kind == weather::Kind::Rain && w.strength > 0 && weather::Outdoors();
	ms = std::min(ms, 120.F);
	if (raining) {
		// (On a dry screen the first rain sets it at once.)
		const float toward = LensStormFor(w.strength);
		LensStorm = LensWet() ? LensStorm + (toward - LensStorm) * std::min(ms / 3000.F, 1.F) : toward;
	}
	const float knob = std::min(setting * LensStorm, 3.F);
	if (raining) {
		const float s = w.strength;
		const float many = knob * std::clamp(atmosphere::Value("lens_drops", 1.F), 0.F, 20.F);
		const float pools = std::clamp(atmosphere::Value("lens_pools", 0.45F), 0.F, 1.F);
		float x;
		float y;
		// Droplets, far the most of what lands (and the first to be left out when the screen is full).
		for (int i = LensOccurrences((6.F + 27.F * s) * many, ms); i > 0; i--) {
			if (LensWaters.size() + 150 < LensMostWater && LensSpot(x, y)) {
				const float size = Random(0, 1);
				LensLand(x, y, unit * (1.F + 1.7F * size * size), Random(3000, 7000) + 3000 * size, unit);
			}
		}
		// Drops. Rain doesn't fall evenly: a good part of it lands on or beside water that is already there, which
		// is how pools build up.
		for (int i = LensOccurrences((0.6F + 3.F * s) * many, ms); i > 0; i--) {
			const float size = Random(0, 1);
			const float r = unit * (2.75F + 2.7F * size * size);
			bool placed = false;
			if (Random(0, 1) < pools && !LensWaters.empty()) {
				for (int tries = 0; tries < 5 && !placed; tries++) {
					const LensWater &near = LensWaters[NextRandom() % LensWaters.size()];
					if (near.kind != LensKind::Drop && near.kind != LensKind::Pearl)
						continue;
					const float angle = Random(0, 2 * Pi);
					const float far = (near.want + r) * Random(0.5F, 1.F);
					x = near.x + std::cos(angle) * far;
					y = near.y + std::sin(angle) * far * 0.8F;
					placed = true;
				}
			}
			if (!placed && !LensSpot(x, y))
				continue;
			const float life = Random(7000, 15000);
			LensLand(x, y, r, life, unit);
			// Water on glass is never round: most drops land as two or three lobes run together.
			for (int n = static_cast<int>(Random(0, 2.8F)); n > 0; n--) {
				const float angle = Random(0, 2 * Pi);
				const float lobe = r * Random(0.5F, 0.8F);
				const float far = (r + lobe) * Random(0.45F, 0.62F);
				if (LensWater *piece = LensPut(x + std::cos(angle) * far, y + std::sin(angle) * far, lobe, life * Random(0.85F, 1.1F), LensKind::Drop))
					piece->r = lobe * 0.45F;
			}
		}
		// A heavy drop now and then, in a downpour more often: it throws a few droplets round it as it lands.
		for (int i = LensOccurrences((0.045F + 0.33F * s * s) * many, ms); i > 0; i--) {
			if (!LensSpot(x, y))
				continue;
			const float r = unit * Random(4.6F, 6.6F);
			const float life = Random(9000, 16000);
			LensLand(x, y, r, life, unit);
			for (int n = 1 + static_cast<int>(Random(0, 2.99F)); n > 0; n--) {
				const float angle = Random(0, 2 * Pi);
				const float lobe = r * Random(0.45F, 0.75F);
				const float far = (r + lobe) * Random(0.45F, 0.6F);
				if (LensWater *piece = LensPut(x + std::cos(angle) * far, y + std::sin(angle) * far, lobe, life, LensKind::Drop))
					piece->r = lobe * 0.45F;
			}
			for (int n = static_cast<int>(Random(0, 3.99F)); n > 0; n--) {
				const float angle = Random(0, 2 * Pi);
				const float far = r * Random(1.9F, 3.2F);
				LensLand(x + std::cos(angle) * far, y + std::sin(angle) * far, unit * Random(0.7F, 1.4F), Random(2000, 5000), unit);
			}
		}
	}

	LensGatherWait -= ms;
	if (LensGatherWait <= 0) {
		LensGatherWait = 120;
		LensGather(unit, runs, raining);
	}
	// Away from the rain (in the dungeon, or after a storm) the screen dries off faster.
	const float drying = raining ? 1.F : (weather::Outdoors() ? 1.6F : 5.F);
	const int steps = std::clamp(static_cast<int>(std::ceil(ms / 12.F)), 1, 10);
	for (int i = 0; i < steps; i++)
		LensStep(ms / static_cast<float>(steps), unit, drying, w.wind);
}

/** @brief A colour as bytes, as bright as the light on it (full at 1 and above). */
Rgb LitColour(const std::array<float, 3> &colour, const hd::light::Rgb &light, float least = 0)
{
	const Rgb hue = InLight(colour, light);
	const float bright = std::clamp(BrightnessOf(light), least, 1.F);
	return { static_cast<uint8_t>(hue.r * bright), static_cast<uint8_t>(hue.g * bright), static_cast<uint8_t>(hue.b * bright) };
}

/** @brief Mist by the stream and between the graves (idea 18), and creeping out of the cathedral's door (idea 21). */
void AdvanceFog(float ms)
{
	const float dt = ms / 1000.F;
	const weather::State &sky = weather::Current();
	const float lying = AirStrength(atmosphere::Knob::Fog) * atmosphere::Value("town_fog", 0);
	// Thicker when the ground is wet, after rain.
	const float target = std::min(lying * (1 + 0.6F * sky.wet), 80.F);
	int lyingNow = 0;
	int doorNow = 0;
	for (const Fog &fog : Fogs)
		(fog.door ? doorNow : lyingNow)++;
	const std::vector<Point> &stream = Stream();
	const Vec drift { sky.wind * 7, 0 };
	if (static_cast<float>(lyingNow) < target) {
		for (int i = AirCount(target / 5.F, ms); i > 0; i--) {
			// By the water, or among the graves; only where it is in view or just outside it.
			Vec pos;
			if (!stream.empty() && Random(0, 1) < 0.6F) {
				const Point tile = stream[NextRandom() % stream.size()];
				pos = TileCentre(tile) + Vec { Random(-70, 70), Random(-35, 35) };
			} else {
				pos = FloorToWorld(Random(GraveyardX0, GraveyardX1), Random(GraveyardY0, GraveyardY1));
			}
			if (OutOfView(pos, 220))
				continue;
			Fogs.push_back({ pos, drift + Vec { Random(-2.5F, 2.5F), Random(-1.2F, 1.2F) }, 0, Random(14000, 24000), Random(70, 130), false });
		}
	}
	// The cathedral breathes cold out of its door, more the deeper the hero has been.
	const float cathedral = AirStrength(atmosphere::Knob::Cathedral);
	if (cathedral > 0 && leveltype == DTYPE_TOWN) {
		std::array<hd::light::Lamp, 32> lamps;
		const int count = hd::light::Lamps(lamps.data(), static_cast<int>(lamps.size()));
		const float deep = MyPlayer != nullptr ? std::clamp(static_cast<float>(DeepestDungeonLevel(*MyPlayer)) / 16.F, 0.F, 1.F) : 0.F;
		const float want = atmosphere::Value("cathedral_mist", 0) * cathedral * (0.4F + 0.6F * deep);
		for (int l = 0; l < count; l++) {
			const hd::light::Lamp &lamp = lamps[static_cast<size_t>(l)];
			const float out = std::hypot(lamp.outX, lamp.outY);
			if (!lamp.door || out < 0.01F || static_cast<float>(doorNow) >= want)
				continue;
			for (int i = AirCount(want / 5.F, ms); i > 0; i--) {
				// It comes out of the doorway itself, in small puffs that roll out down the path, spreading and thinning
				// as they go; it does not gather in front of the door (Curtis 2026-11-14).
				const float along = Random(-0.75F, -0.3F);
				const float side = Random(-0.3F, 0.3F);
				const Vec pos = FloorToWorld(lamp.x + lamp.outX / out * along - lamp.outY / out * side, lamp.y + lamp.outY / out * along + lamp.outX / out * side);
				if (OutOfView(pos, 220))
					continue;
				const Vec way = FloorToWorld(lamp.outX / out, lamp.outY / out);
				Fogs.push_back({ pos, way * (Random(24, 34) / std::max(Length(way), 1.F)) + Vec { Random(-2.F, 2.F), 0 }, 0, Random(6000, 9000), Random(16, 22), true, Random(50, 80) });
			}
		}
	}
	for (size_t i = 0; i < Fogs.size();) {
		Fog &fog = Fogs[i];
		fog.age += ms;
		fog.pos = fog.pos + fog.vel * dt;
		// The door's mist comes out with a push and slows as it spreads.
		if (fog.door)
			fog.vel = fog.vel * std::max(0.F, 1 - 0.22F * dt);
		if (fog.age >= fog.life || OutOfView(fog.pos, 500)) {
			Fogs[i] = Fogs.back();
			Fogs.pop_back();
		} else {
			i++;
		}
	}
}

/** @brief The fountain drops water into its basin (idea 19). The stream is left alone but for the rain's rings: glints running down it read as clutter (Curtis 2026-11-14). */
void AdvanceWater(float ms)
{
	const float dt = ms / 1000.F;
	const float strength = AirStrength(atmosphere::Knob::Water) * atmosphere::Value("town_water", 0);
	if (strength > 0) {
		const Vec fountain = FloorToWorld(FountainX, FountainY);
		if (FountainRuns() && !OutOfView(fountain, 60)) {
			// Water runs off the pillar all round and falls into the basin, whose surface glints where it lands.
			const float spout = atmosphere::Value("fountain_height", 26);
			const float basin = atmosphere::Value("fountain_basin", 13);
			for (int i = AirCount(18 * strength, ms); i > 0 && Sprays.size() < 80; i--) {
				const float angle = Random(0, 2 * Pi);
				const Vec out { std::cos(angle), std::sin(angle) * 0.5F };
				Sprays.push_back({ fountain + out * 5, out * Random(10, 18), spout, Random(4, 14), 0, Random(450, 600) });
			}
			for (int i = AirCount(7 * strength, ms); i > 0; i--) {
				const float angle = Random(0, 2 * Pi);
				const float reach = Random(11, 21);
				Glints.push_back({ fountain + Vec { std::cos(angle) * reach, std::sin(angle) * reach * 0.5F - basin }, { 0, 0 }, 0, Random(400, 900), Random(1.2F, 3) });
			}
		}
	}
	for (size_t i = 0; i < Glints.size();) {
		Glint &glint = Glints[i];
		glint.age += ms;
		glint.pos = glint.pos + glint.vel * dt;
		if (glint.age >= glint.life) {
			Glints[i] = Glints.back();
			Glints.pop_back();
		} else {
			i++;
		}
	}
	for (size_t i = 0; i < Sprays.size();) {
		FountainDrop &spray = Sprays[i];
		spray.age += ms;
		spray.vz -= 160 * dt;
		spray.z = std::max(spray.z + spray.vz * dt, atmosphere::Value("fountain_basin", 13));
		spray.pos = spray.pos + spray.vel * dt;
		if (spray.age >= spray.life) {
			Sprays[i] = Sprays.back();
			Sprays.pop_back();
		} else {
			i++;
		}
	}
}

/** @brief A few dead leaves lift off the ground and tumble away with the wind, more of them in a storm (idea 20). */
void AdvanceLeaves(float ms)
{
	const float dt = ms / 1000.F;
	const float strength = AirStrength(atmosphere::Knob::Wind) * atmosphere::Value("town_leaves", 0);
	const float wind = weather::Current().wind;
	if (strength > 0 && Leaves.size() < 24) {
		for (int i = AirCount(strength * (0.15F + 6 * wind * wind), ms); i > 0; i--) {
			const std::optional<Vec> pos = OpenSpotInView(-30);
			if (!pos)
				continue;
			Leaf leaf;
			leaf.pos = *pos;
			// With the wind (from the left when it is above 0), or a slow drift when the air is still.
			const float push = std::abs(wind) > 0.1F ? wind : (Random(0, 1) < 0.5F ? -0.1F : 0.1F);
			leaf.vel = { push * Random(110, 190), Random(-10, 10) };
			leaf.age = 0;
			leaf.life = Random(1800, 3600);
			leaf.phase = Random(0, 2 * Pi);
			leaf.hop = Random(4, 13);
			leaf.length = Random(6.5F, 9.5F);
			// Rust, brown and a dull ochre.
			const float shade = Random(0, 1);
			leaf.colour = { 0.5F + 0.24F * shade, 0.26F + 0.24F * shade * shade, 0.1F + 0.05F * shade };
			Leaves.push_back(leaf);
		}
	}
	for (size_t i = 0; i < Leaves.size();) {
		Leaf &leaf = Leaves[i];
		leaf.age += ms;
		leaf.pos = leaf.pos + leaf.vel * dt;
		float x;
		float y;
		WorldToFloor(leaf.pos, x, y);
		// It stops against a wall or a trunk.
		if (leaf.age >= leaf.life || hd::light::Blocks(static_cast<int>(std::lround(x)), static_cast<int>(std::lround(y)))) {
			Leaves[i] = Leaves.back();
			Leaves.pop_back();
		} else {
			i++;
		}
	}
}

void AdvanceTownAir(float ms)
{
	if (leveltype != DTYPE_TOWN || !AirLit) {
		Fogs.clear();
		Glints.clear();
		Sprays.clear();
		Leaves.clear();
		return;
	}
	AdvanceFog(ms);
	AdvanceWater(ms);
	AdvanceLeaves(ms);
}

void AdvanceAir(float ms)
{
	const FramePartScope part(FramePart::Atmosphere);
	// The moments' news of this frame, for the dust (taken here so none of it waits for a floor that has dust).
	moments::Advance(ms);
	props::Advance(ms);
	crows::Advance(ms);
	QuietJustStarted = moments::TakeQuietStarted();
	DoorsJustOpened.clear();
	int doorX;
	int doorY;
	while (moments::TakeDoorOpened(doorX, doorY))
		DoorsJustOpened.push_back({ doorX, doorY });
	Stir = std::max(0.F, Stir - ms / 10000.F);
	if (!Enabled()) {
		Motes.clear();
		Wisps.clear();
		Drips.clear();
		Swarms.clear();
		Fogs.clear();
		Glints.clear();
		Sprays.clear();
		Leaves.clear();
		return;
	}
	AdvanceTownAir(ms);
	AdvanceFlutter(ms);
	AdvanceDust(ms);
	AdvanceMist(ms);
	AdvanceDrips(ms);
	AdvanceFlies(ms);
	AdvanceMarks();
}

void ClearAir()
{
	Fogs.clear();
	Glints.clear();
	Sprays.clear();
	Leaves.clear();
	StreamFound = false;
	WaterMasks.clear();
	Motes.clear();
	Wisps.clear();
	Drips.clear();
	Swarms.clear();
	SwarmScatter.clear();
	CorpseSeenAt.clear();
	Marks.clear();
	Stir = 0;
}

bool KeepBloodMark(Vec pos, float size, Rgb colour)
{
	if (!AirLit || atmosphere::Strength(atmosphere::Knob::Marks) <= 0)
		return false;
	AddMark(pos, MarkKind::Blood, size, colour);
	return true;
}

} // namespace

Element ElementOf(DamageType type, bool spell)
{
	switch (type) {
	case DamageType::Fire: return Element::Fire;
	case DamageType::Lightning: return Element::Lightning;
	case DamageType::Cold: return Element::Cold;
	case DamageType::Chaos: return Element::Chaos;
	// A physical spell is bone; the table skills give blood and holy spells their own look (TableSkillLook).
	case DamageType::Physical: return spell ? Element::Bone : Element::Physical;
	}
	return Element::Physical;
}

std::array<uint8_t, 3> LightColourOf(const Missile &missile)
{
	if (missile._mitype == MissileID::TownPortal)
		return { 110, 150, 255 };
	if (missile._mitype == MissileID::RedPortal)
		return { 255, 70, 60 };
	const GraphicLook look = LookOf(missile._miAnimType);
	Element element = look.element;
	if (missile.poe2.vfxElement >= 0)
		element = static_cast<Element>(missile.poe2.vfxElement);
	else if (look.burst == 0 && !look.projectile)
		element = ElementOf(missile.poe2.damageType >= 0 ? static_cast<DamageType>(missile.poe2.damageType) : GetMissileData(missile._mitype).damageType(), true);
	const Rgb mid = ColoursOf(element).mid;
	return { mid.r, mid.g, mid.b };
}

bool Enabled()
{
#ifdef USE_SDL1
	return false;
#else
	return HasEnhancements() && !HeadlessMode && *GetOptions().Graphics.modernEffects;
#endif
}

bool DebrisEnabled()
{
	return Enabled() && *GetOptions().Graphics.physicsDebris;
}

#if !defined(USE_SDL1) && !defined(USE_SDL3)
namespace {

SDL_Surface *FloorSurface = nullptr;
/** @brief Whether FloorSurface holds the floor of the frame about to be shown. */
bool FloorFresh = false;
/** @brief Idea 66: the stream was in view last frame with its reflections on, so this frame's need the floor's copy. */
bool StreamSeen = false;
/** @brief Idea 66: a hero or townsperson drawn into this frame's world: where (the sprite's lower left, in the world's own pixels before any zoom) and which picture. */
struct MirroredFigure {
	int x;
	int y;
	ClxSprite sprite;
};
std::vector<MirroredFigure> MirroredFigures;

/** @brief Solid where a hero or monster standing in front of a portal or a flame was drawn this frame, the size of the world. */
SDL_Surface *FrontSurface = nullptr;
/** @brief Where FrontSurface starts in the surface the world is drawn on. */
Point FrontOrigin;
bool FrontFresh = false;
bool FrontUsed = false;
/** @brief A wall, pillar or arch in front of a portal, in the front record: it hides the portals but not the flames. */
constexpr uint8_t FrontPiece = 128;
/** @brief The world's pixels under a standing piece before it's drawn, and where (see BeginFrontPiece). */
std::vector<uint8_t> PieceBefore;
SDL_Rect PieceArea {};
/**
 * POE2 Mashup: whether the floor's copy and the front record were this frame's when the effects were last drawn: a
 * frame that shows the same world again (KeepWorld) has them as that one did.
 */
bool FloorFreshDrawn = false;
bool FrontFreshDrawn = false;

} // namespace

void KeepWorld()
{
	FloorFresh = FloorFreshDrawn && FloorSurface != nullptr;
	FrontFresh = FrontFreshDrawn && FrontSurface != nullptr;
}

bool WantsFloorCopy()
{
	// The portals too: without a copy their seals went over rocks and walls, except while a ripple happened to need one.
	// And the stream's reflections, which leave out the water something stands in front of.
	return Enabled() && (StreamSeen || !Sigils.empty() || !Rituals.empty() || !IceSpikes.empty() || !Miasmas.empty() || !Lobs.empty() || !Cracks.empty() || !Rings.empty() || !FrameGlows.empty() || !Portals.empty() || !ClosingPortals.empty());
}

void CopyFloor(const Surface &world)
{
	if (FloorSurface == nullptr || FloorSurface->w != world.w() || FloorSurface->h != world.h()) {
		if (FloorSurface != nullptr)
			SDL_FreeSurface(FloorSurface);
		FloorSurface = SDL_CreateRGBSurfaceWithFormat(0, world.w(), world.h(), 8, SDL_PIXELFORMAT_INDEX8);
		if (FloorSurface == nullptr)
			return;
	}
	for (int y = 0; y < world.h(); y++)
		std::memcpy(static_cast<uint8_t *>(FloorSurface->pixels) + static_cast<ptrdiff_t>(y) * FloorSurface->pitch, world.at(0, y), world.w());
	FloorFresh = true;
	MirroredFigures.clear();
}

Surface FloorCopy()
{
	return FloorSurface != nullptr ? Surface(FloorSurface) : Surface();
}

bool InFrontOfEffects(Point tile)
{
	if (!FrontFresh)
		return false;
	// In front: nearer the camera than the portal's own tile (or on it), and close enough to overlap it on screen.
	const auto inFront = [&](const PortalFx &portal) {
		return tile.WalkingDistance(portal.tile) <= (portal.red ? 3 : 2) && tile.x + tile.y >= portal.tile.x + portal.tile.y;
	};
	bool front = std::any_of(ClosingPortals.begin(), ClosingPortals.end(), inFront);
	for (const auto &[missile, portal] : Portals)
		front = front || inFront(portal);
	// A flame's light and embers rise well above its object, so they reach a row further; every flame it stands in
	// front of is noted, for the flames to go under it.
	for (int i = 0; i < ActiveObjectCount; i++) {
		const int id = ActiveObjects[i];
		const Object &object = Objects[id];
		if (!IsFlameObject(object) || tile.WalkingDistance(object.position) > 3 || tile.x + tile.y <= object.position.x + object.position.y)
			continue;
		FlameBehind[id] = true;
		front = true;
	}
	return front;
}

bool StandsInFrontOfPortal(Point tile)
{
	if (!FrontFresh)
		return false;
	// Nearer the camera than the portal (a piece on its own row is beside it) and close enough to cover some of it: the
	// tallest walls rise far above their tile, so a piece many rows in front can still hide a portal's foot.
	const auto inFront = [&](const PortalFx &portal) {
		const int depth = (tile.x + tile.y) - (portal.tile.x + portal.tile.y);
		const int side = std::abs((tile.x - tile.y) - (portal.tile.x - portal.tile.y));
		return depth > 0 && depth <= 20 && side <= (portal.red ? 6 : 5);
	};
	if (std::any_of(ClosingPortals.begin(), ClosingPortals.end(), inFront))
		return true;
	return std::any_of(Portals.begin(), Portals.end(), [&](const auto &entry) { return inFront(entry.second); });
}

void BeginFrontPiece(const Surface &out, Point topLeft, Size size)
{
	PieceArea = {};
	if (!FrontFresh)
		return;
	const int x0 = std::max(topLeft.x, 0);
	const int y0 = std::max(topLeft.y, 0);
	const int x1 = std::min(topLeft.x + size.width, out.w());
	const int y1 = std::min(topLeft.y + size.height, out.h());
	if (x1 <= x0 || y1 <= y0)
		return;
	PieceArea = { x0, y0, x1 - x0, y1 - y0 };
	PieceBefore.resize(static_cast<size_t>(PieceArea.w) * PieceArea.h);
	for (int y = 0; y < PieceArea.h; y++)
		std::memcpy(&PieceBefore[static_cast<size_t>(y) * PieceArea.w], out.at(PieceArea.x, PieceArea.y + y), PieceArea.w);
}

void EndFrontPiece(const Surface &out)
{
	if (!FrontFresh || PieceArea.w <= 0 || PieceArea.h <= 0)
		return;
	// Where the piece drew, the world's pixels go back over the portals. A hero or monster already marked there stays
	// marked as one, so the flames behind it still go under it.
	const int offsetX = out.region.x - FrontOrigin.x;
	const int offsetY = out.region.y - FrontOrigin.y;
	for (int y = 0; y < PieceArea.h; y++) {
		const int my = offsetY + PieceArea.y + y;
		if (my < 0 || my >= FrontSurface->h)
			continue;
		const uint8_t *before = &PieceBefore[static_cast<size_t>(y) * PieceArea.w];
		const uint8_t *now = out.at(PieceArea.x, PieceArea.y + y);
		uint8_t *mask = static_cast<uint8_t *>(FrontSurface->pixels) + static_cast<ptrdiff_t>(my) * FrontSurface->pitch;
		for (int x = 0; x < PieceArea.w; x++) {
			const int mx = offsetX + PieceArea.x + x;
			if (now[x] == before[x] || mx < 0 || mx >= FrontSurface->w || mask[mx] != 0)
				continue;
			mask[mx] = FrontPiece;
			FrontUsed = true;
		}
	}
	PieceArea = {};
}

void BeginFront(const Surface &world)
{
	FrontFresh = false;
	FrontUsed = false;
	FlameBehind.fill(false);
	const bool flames = std::any_of(ActiveObjects, ActiveObjects + ActiveObjectCount, [](int id) { return IsFlameObject(Objects[id]); });
	if (!Enabled() || (Portals.empty() && ClosingPortals.empty() && !flames))
		return;
	if (FrontSurface == nullptr || FrontSurface->w != world.w() || FrontSurface->h != world.h()) {
		if (FrontSurface != nullptr)
			SDL_FreeSurface(FrontSurface);
		FrontSurface = SDL_CreateRGBSurfaceWithFormat(0, world.w(), world.h(), 8, SDL_PIXELFORMAT_INDEX8);
		if (FrontSurface == nullptr)
			return;
	}
	for (int y = 0; y < FrontSurface->h; y++)
		std::memset(static_cast<uint8_t *>(FrontSurface->pixels) + static_cast<ptrdiff_t>(y) * FrontSurface->pitch, 0, FrontSurface->w);
	FrontOrigin = { world.region.x, world.region.y };
	FrontFresh = true;
}

void MarkFront(const Surface &out, Point position, ClxSprite sprite)
{
	if (!FrontFresh)
		return;
	SDL_Rect region = out.region;
	region.x -= FrontOrigin.x;
	region.y -= FrontOrigin.y;
	if (region.x < 0 || region.y < 0 || region.x >= FrontSurface->w || region.y >= FrontSurface->h)
		return;
	region.w = std::min(region.w, FrontSurface->w - region.x);
	region.h = std::min(region.h, FrontSurface->h - region.y);
	// Every pixel of the sprite marks solid, its black ones too.
	static const std::array<uint8_t, 256> Solid = [] {
		std::array<uint8_t, 256> table;
		table.fill(255);
		return table;
	}();
	ClxDrawTRN(Surface(FrontSurface, region), position, sprite, Solid.data());
	FrontUsed = true;
}

Surface FrontMask()
{
	return FrontFresh && FrontUsed ? Surface(FrontSurface) : Surface();
}

void NoteReflection(const Surface &out, Point position, ClxSprite sprite)
{
	if (!StreamSeen || !FloorFresh || MirroredFigures.size() >= 24)
		return;
	MirroredFigures.push_back({ out.region.x + position.x, out.region.y + position.y, sprite });
}
#else
void KeepWorld()
{
}

bool WantsFloorCopy()
{
	return false;
}

void CopyFloor(const Surface &)
{
}

Surface FloorCopy()
{
	return {};
}

bool InFrontOfEffects(Point)
{
	return false;
}

bool StandsInFrontOfPortal(Point)
{
	return false;
}

void BeginFrontPiece(const Surface &, Point, Size)
{
}

void EndFrontPiece(const Surface &)
{
}

void BeginFront(const Surface &)
{
}

void MarkFront(const Surface &, Point, ClxSprite)
{
}

void NoteReflection(const Surface &, Point, ClxSprite)
{
}

Surface FrontMask()
{
	return {};
}
#endif

void Clear()
{
	LensClear();
	Particles.clear();
	Debris.clear();
	LootBeams.clear();
	LootSeenAt.clear();
	Rings.clear();
	Bolts.clear();
	Sigils.clear();
	Rituals.clear();
	Cracks.clear();
	Beams.clear();
	Portals.clear();
	ClosingPortals.clear();
	IceSpikes.clear();
	Miasmas.clear();
	Lobs.clear();
	ThornBursts.clear();
	ThornsReadyAt.fill(0);
	Sweeps.clear();
	FrameGlows.clear();
	FrameComets.clear();
	Trails.clear();
	SeenBursts.clear();
	Emitters.clear();
	Drops.clear();
	Splashes.clear();
	HotSpots.clear();
	SteadySpots.clear();
	Halos.clear();
	QuestMarks.clear();
	QuestMarkSince.clear();
	LastModes.clear();
	LastStatus.clear();
	ClearAir();
}

void Sigil(Point tile, int radiusTiles, int durationMs, Element element)
{
	TelemetryEffect("vfx", StrCat("Sigil ", magic_enum::enum_name(element)), tile.x, tile.y);
	if (!Enabled())
		return;
	SigilFx sigil;
	sigil.pos = TileCentre(tile);
	sigil.radius = TileRadius * std::max(radiusTiles, 1);
	sigil.life = static_cast<float>(std::max(durationMs, 300)) + 350;
	sigil.colours = ColoursOf(element);
	sigil.seed = NextRandom() | 1;
	sigil.glyphs = 8 + static_cast<int>(NextRandom() % 5);
	sigil.star = 5 + static_cast<int>(NextRandom() % 3);
	if (const SkillLook *look = CurrentSkillLook(); look != nullptr) {
		sigil.radius *= look->size;
		sigil.life *= Lifetime(*look);
		sigil.colours = Tinted(sigil.colours, *look);
	}
	Sigils.push_back(sigil);
}

/**
 * @brief Frost grows over the ground from a spike's foot like frost on a window: branches with feathered twigs off them.
 * Bone draws the same lines as cracks in the earth.
 */
void GrowFrost(IceSpikeFx &fx, float size)
{
	const int branches = 9 + static_cast<int>(NextRandom() % 3);
	for (int i = 0; i < branches; i++) {
		float angle = (2 * Pi * i) / branches + Random(-0.2F, 0.2F);
		const float length = Random(0.9F, 1.5F) * TileRadius * size;
		constexpr int Steps = 5;
		Vec at = Vec { std::cos(angle), std::sin(angle) } * (TileRadius * 0.35F * size);
		FrostLine branch { { Vec { at.x, at.y * 0.5F } }, 0 };
		for (int s = 1; s <= Steps; s++) {
			angle += Random(-0.18F, 0.18F);
			at = at + Vec { std::cos(angle), std::sin(angle) } * (length / Steps);
			branch.points.push_back({ at.x, at.y * 0.5F });
			if (s < Steps - 1) {
				for (const float side : { -1.F, 1.F }) {
					const float twig = angle + side * Random(0.85F, 1.15F);
					const float reach = length * Random(0.22F, 0.36F) * (1 - static_cast<float>(s) / Steps);
					const Vec end = at + Vec { std::cos(twig), std::sin(twig) } * reach;
					fx.frost.push_back({ { { at.x, at.y * 0.5F }, { end.x, end.y * 0.5F } }, static_cast<float>(s) / Steps });
				}
			}
		}
		fx.frost.push_back(std::move(branch));
	}
}

void IceSpike(Point tile, int delayMs, float size)
{
	TelemetryEffect("vfx", "IceSpike", tile.x, tile.y);
	if (!Enabled())
		return;
	if (const SkillLook *look = CurrentSkillLook(); look != nullptr)
		size *= look->size;
	IceSpikeFx fx;
	fx.pos = TileCentre(tile);
	fx.wait = static_cast<float>(std::max(delayMs, 0));
	fx.size = size;
	fx.stand = IceSpikeStand;
	fx.life = fx.wait + IceSpikeStand + IceSpikeShatter + IceSpikeFrost;
	// Like a cluster of grim pillars: one great pillar in the middle, a tight crown of much smaller ones packed round its
	// foot leaning a little out, and a few small shards at the edge.
	fx.crystals.push_back({ { Random(-2, 2), Random(-1, 1) }, { Random(-0.05F, 0.05F), 0 }, Random(120, 136) * size, 24 * size, 0 });
	const int crown = 8 + static_cast<int>(NextRandom() % 3);
	for (int i = 0; i < crown; i++) {
		const float angle = (2 * Pi * i) / crown + Random(-0.2F, 0.2F);
		const float out = Random(10, 17) * size;
		const Vec dir { std::cos(angle), std::sin(angle) * 0.5F };
		const float lean = Random(0.15F, 0.35F);
		fx.crystals.push_back({ dir * out, { dir.x * lean, dir.y * lean * 0.6F }, Random(24, 48) * size, Random(9, 13) * size, Random(5, 30) });
	}
	const int edge = 6 + static_cast<int>(NextRandom() % 3);
	for (int i = 0; i < edge; i++) {
		const float angle = (2 * Pi * i) / edge + Random(-0.35F, 0.35F);
		const float out = Random(20, 29) * size;
		const Vec dir { std::cos(angle), std::sin(angle) * 0.5F };
		const float lean = Random(0.4F, 0.65F);
		fx.crystals.push_back({ dir * out, { dir.x * lean, dir.y * lean * 0.6F }, Random(10, 20) * size, Random(5, 8) * size, Random(20, 45) });
	}
	GrowFrost(fx, size);
	// Draw the ones at the back first.
	std::sort(fx.crystals.begin(), fx.crystals.end(), [](const Crystal &a, const Crystal &b) { return a.base.y < b.base.y; });
	IceSpikes.push_back(std::move(fx));
	// While it waits, cold light gathers on the ground and a little mist rises.
	const Vec pos = TileCentre(tile);
	const Colours c = ColoursOf(Element::Cold);
	AddRing(pos, TileRadius * 1.2F * size, TileRadius * 0.2F * size, std::max(delayMs, 100) + 60.F, 0, c.mid, 0.35F, true, true);
	Spray(pos, Scaled(4 * size), 5, 30, 600, 1000, Shape::Puff, { 160, 200, 235 }, { 100, 130, 170 }, 8, 20, 0, 20, -5, 0.5F, 0.2F);
}

/** @brief How long bone spikes stand before they crumble, how long a cage stands at least, and how long their cracks linger, in ms. */
constexpr float BoneSpikeStand = 420;
constexpr float BoneCageMinStand = 300;
constexpr float BoneLinger = 900;

/** @brief A bone spike cluster or cage, filled in by the caller: sorted back to front and its ground cracks grown. */
void AddBoneSpikes(IceSpikeFx fx, int delayMs)
{
	GrowFrost(fx, fx.size * 0.8F);
	std::sort(fx.crystals.begin(), fx.crystals.end(), [](const Crystal &a, const Crystal &b) { return a.base.y < b.base.y; });
	IceSpikes.push_back(std::move(fx));
	// While it waits, the ground darkens and a little grit rises.
	const Vec pos = IceSpikes.back().pos;
	const float size = IceSpikes.back().size;
	AddRing(pos, TileRadius * 1.1F * size, TileRadius * 0.2F * size, std::max(delayMs, 100) + 60.F, 0, { 95, 82, 64 }, 0.35F, true, true, true);
	Spray(pos, Scaled(3 * size), 5, 30, 600, 1000, Shape::Puff, { 150, 138, 118 }, { 95, 86, 72 }, 6, 16, 0, 20, -5, 0.5F, 0.25F);
}

void BoneSpikes(Point tile, int delayMs, float size)
{
	TelemetryEffect("vfx", "BoneSpikes", tile.x, tile.y);
	if (!Enabled())
		return;
	if (const SkillLook *look = CurrentSkillLook(); look != nullptr)
		size *= look->size;
	IceSpikeFx fx;
	fx.kind = SpikeKind::Bone;
	fx.pos = TileCentre(tile);
	fx.wait = static_cast<float>(std::max(delayMs, 0));
	fx.size = size;
	fx.stand = BoneSpikeStand;
	fx.life = fx.wait + fx.stand + IceSpikeShatter + BoneLinger;
	// A jagged clump of curved spikes like tusks: two big ones hooking apart, and smaller ones splayed round them.
	const float hook = Random(0, 1) < 0.5F ? -1.F : 1.F;
	fx.crystals.push_back({ { Random(-4, 0) * size, Random(-1, 1) }, { -0.08F * hook, 0 }, Random(64, 78) * size, 15 * size, 0, { -16 * hook * size, 0 } });
	fx.crystals.push_back({ { Random(2, 6) * size, Random(-1, 2) }, { 0.12F * hook, 0 }, Random(46, 58) * size, 12 * size, Random(10, 25), { 14 * hook * size, 0 } });
	const int around = 4 + static_cast<int>(NextRandom() % 3);
	for (int i = 0; i < around; i++) {
		const float angle = (2 * Pi * i) / around + Random(-0.4F, 0.4F);
		const float out = Random(12, 22) * size;
		const Vec dir { std::cos(angle), std::sin(angle) * 0.5F };
		const float lean = Random(0.25F, 0.5F);
		fx.crystals.push_back({ dir * out, { dir.x * lean, dir.y * lean * 0.6F }, Random(18, 34) * size, Random(6, 9) * size, Random(15, 50), dir * (Random(4, 10) * size) });
	}
	AddBoneSpikes(std::move(fx), delayMs);
}

void BoneCage(Point tile, int delayMs, float size, int standMs)
{
	TelemetryEffect("vfx", "BoneCage", tile.x, tile.y);
	if (!Enabled())
		return;
	if (const SkillLook *look = CurrentSkillLook(); look != nullptr)
		size *= look->size;
	IceSpikeFx fx;
	fx.kind = SpikeKind::Cage;
	fx.pos = TileCentre(tile);
	fx.wait = static_cast<float>(std::max(delayMs, 0));
	fx.size = size;
	fx.stand = std::max(static_cast<float>(standMs), BoneCageMinStand);
	fx.life = fx.wait + fx.stand + IceSpikeShatter + BoneLinger;
	// A ring of ribs bursts up round the trapped and hooks in over them, rising one after another round the ring.
	const float ring = TileRadius * 0.95F * size;
	const int ribs = 10;
	const float start = Random(0, 2 * Pi);
	for (int i = 0; i < ribs; i++) {
		const float angle = start + (2 * Pi * i) / ribs + Random(-0.12F, 0.12F);
		const Vec dir { std::cos(angle), std::sin(angle) * 0.5F };
		fx.crystals.push_back({ dir * ring, { -dir.x * 0.05F, -dir.y * 0.03F }, Random(72, 92) * size, Random(10, 13) * size, static_cast<float>(i * 14) + Random(0, 10), dir * (-ring * Random(0.45F, 0.58F)) });
	}
	// Broken shards jut out round its foot.
	const int shards = 6 + static_cast<int>(NextRandom() % 3);
	for (int i = 0; i < shards; i++) {
		const float angle = (2 * Pi * i) / shards + Random(-0.3F, 0.3F);
		const Vec dir { std::cos(angle), std::sin(angle) * 0.5F };
		const float lean = Random(0.4F, 0.7F);
		fx.crystals.push_back({ dir * (ring * Random(1.2F, 1.45F)), { dir.x * lean, dir.y * lean * 0.6F }, Random(14, 26) * size, Random(5, 8) * size, Random(30, 120), dir * (Random(3, 8) * size) });
	}
	AddBoneSpikes(std::move(fx), delayMs);
}

namespace {

/** @brief A keyed spike or pod standing on its own, with the earth cracked round its foot. */
IceSpikeFx StandingSpike(SpikeKind kind, Point tile, float stand, uint32_t key)
{
	IceSpikeFx fx;
	fx.kind = kind;
	fx.key = key;
	fx.pos = TileCentre(tile);
	fx.wait = 0;
	fx.size = 0.6F;
	fx.stand = std::max(stand, 200.F);
	fx.life = fx.stand + IceSpikeShatter + BoneLinger;
	return fx;
}

} // namespace

void Miasma(Point tile, int radiusTiles, int durationMs, MiasmaKind kind, uint32_t key)
{
	TelemetryEffect("vfx", StrCat("Miasma ", magic_enum::enum_name(kind)), tile.x, tile.y);
	if (!Enabled())
		return;
	MiasmaFx fx;
	fx.pos = TileCentre(tile);
	fx.radius = TileRadius * (static_cast<float>(std::max(radiusTiles, 1)) + 0.5F);
	fx.life = static_cast<float>(std::max(durationMs, 200)) + MiasmaFadeMs;
	fx.kind = kind;
	fx.key = key;
	fx.seed = NextRandom() | 1;
	Miasmas.push_back(fx);
	if (kind == MiasmaKind::Gas) {
		// The gas bursts out in a rolling puff before it settles.
		Spray(fx.pos, Scaled(10 * radiusTiles), 30, 40 + 50 * radiusTiles, 900, 1500, Shape::Puff, { 132, 182, 52 }, { 58, 86, 22 }, 12, 34, 5, 25, -4, 0.7F, 0.35F);
	}
}

void Thorns(Point tile, int radiusTiles, int durationMs, uint32_t key)
{
	TelemetryEffect("vfx", "Thorns", tile.x, tile.y);
	if (!Enabled())
		return;
	IceSpikeFx fx = StandingSpike(SpikeKind::Thorn, tile, static_cast<float>(durationMs), key);
	fx.size = 0.8F + 0.3F * static_cast<float>(radiusTiles);
	// Vines writhe up all over the ground, curling over as they go, a thick knot of them at the middle.
	const float reach = TileRadius * (static_cast<float>(std::max(radiusTiles, 1)) + 0.3F);
	const int vines = 7 + 4 * radiusTiles;
	for (int i = 0; i < vines; i++) {
		const float angle = Random(0, 2 * Pi);
		const float d = i < 3 ? Random(0, 10) : std::sqrt(Random(0.05F, 1)) * reach;
		const Vec at { std::cos(angle) * d, std::sin(angle) * d * 0.5F };
		const float side = Random(0, 1) < 0.5F ? -1.F : 1.F;
		const float tall = i < 3 ? Random(46, 60) : Random(24, 44);
		fx.crystals.push_back({ at, { Random(-0.25F, 0.25F), 0 }, tall, Random(5, 8), Random(0, 140), { side * Random(10, 22), Random(4, 10) } });
	}
	AddBoneSpikes(std::move(fx), 0);
}

void EarthWall(Point tile, int lifeMs, uint32_t key)
{
	TelemetryEffect("vfx", "EarthWall", tile.x, tile.y);
	if (!Enabled())
		return;
	IceSpikeFx fx = StandingSpike(SpikeKind::Earth, tile, static_cast<float>(lifeMs), key);
	fx.size = 1;
	// A thick slab of rock in the middle and broken ones leaning on it, the floor heaved up round their foot.
	fx.crystals.push_back({ { Random(-2, 2), Random(-1, 1) }, { Random(-0.05F, 0.05F), 0 }, Random(58, 66), Random(20, 24), 0 });
	for (int i = 0; i < 4; i++) {
		const float side = i % 2 == 0 ? -1.F : 1.F;
		const float out = Random(10, 18) * (i < 2 ? 1.F : 1.6F);
		fx.crystals.push_back({ { side * out, Random(-3, 3) }, { side * Random(0.1F, 0.3F), 0 }, Random(28, 44), Random(12, 17), Random(0, 60) });
	}
	AddBoneSpikes(std::move(fx), 0);
	const Vec pos = TileCentre(tile);
	Spray(pos, Scaled(6), 50, 150, 450, 800, Shape::Chunk, { 110, 98, 82 }, { 60, 52, 42 }, 2.5F, 2, 90, 200, 700, 0.5F, 1);
}

void Bell(Point tile, int lifeMs, uint32_t key)
{
	TelemetryEffect("vfx", "Bell", tile.x, tile.y);
	if (!Enabled())
		return;
	IceSpikeFx fx = StandingSpike(SpikeKind::Bell, tile, static_cast<float>(lifeMs), key);
	fx.size = 1;
	// A broad cone of gold, its crown on top, its lip spread on the floor.
	fx.crystals.push_back({ {}, {}, 84, 46, 0 });
	fx.crystals.push_back({ { 0, -2 }, {}, 100, 12, 0 });
	AddBoneSpikes(std::move(fx), 0);
	Impact(tile, Element::Holy, 1.6F);
}

void BellToll(Point tile, int radiusTiles)
{
	TelemetryEffect("vfx", "BellToll", tile.x, tile.y);
	if (!Enabled())
		return;
	Nova(tile, std::max(radiusTiles, 1), Element::Holy);
	AddRing(TileCentre(tile), 0, TileRadius * (static_cast<float>(radiusTiles) + 0.5F), 380, 4, { 255, 236, 170 }, 0.7F, false, true, true);
}

void Pod(Point tile, int lifeMs, uint32_t key)
{
	TelemetryEffect("vfx", "Pod", tile.x, tile.y);
	if (!Enabled())
		return;
	IceSpikeFx fx = StandingSpike(SpikeKind::Pod, tile, static_cast<float>(lifeMs), key);
	fx.crystals.push_back({ { Random(-3, 3), Random(-2, 2) }, {}, 26, Random(22, 26), 0 });
	AddBoneSpikes(std::move(fx), 0);
}

void Effigy(Point tile, int lifeMs, uint32_t key)
{
	TelemetryEffect("vfx", "Effigy", tile.x, tile.y);
	if (!Enabled())
		return;
	IceSpikeFx fx = StandingSpike(SpikeKind::Effigy, tile, static_cast<float>(lifeMs), key);
	fx.crystals.push_back({ {}, { Random(-0.06F, 0.06F), 0 }, 64, 9, 0 });
	AddBoneSpikes(std::move(fx), 0);
	// It is driven into the ground with a thump and a breath of plague.
	const Vec pos = TileCentre(tile);
	AddRing(pos, 0, TileRadius * 0.9F, 260, 6, { 120, 100, 80 }, 0.45F, false, true, true);
	Spray(pos, Scaled(6), 50, 150, 450, 800, Shape::Chunk, { 70, 58, 45 }, { 40, 34, 28 }, 2.5F, 2, 90, 200, 700, 0.5F, 1);
	Spray(pos + Vec { 0, -60 }, Scaled(8), 10, 40, 900, 1400, Shape::Puff, { 128, 176, 48 }, { 58, 86, 22 }, 6, 18, 5, 20, -10, 0.6F, 0.35F);
}

void EffigyShot(Point tile)
{
	TelemetryEffect("vfx", "EffigyShot", tile.x, tile.y);
	if (!Enabled())
		return;
	const Colours venom = ColoursOf(Element::Poison);
	const Vec eyes = TileCentre(tile) + Vec { 0, -71 };
	AddRing(eyes, 0, 16, 160, 0, venom.core, 0.7F, true, false);
	Spray(eyes, Scaled(5), 20, 60, 300, 500, Shape::Dot, venom.core, venom.mid, 2, 0.8F, 0, 10, 0, 0.5F, 0.9F);
}

void Canister(Point tile, int lifeMs, uint32_t key)
{
	TelemetryEffect("vfx", "Canister", tile.x, tile.y);
	if (!Enabled())
		return;
	IceSpikeFx fx = StandingSpike(SpikeKind::Canister, tile, static_cast<float>(lifeMs), key);
	fx.crystals.push_back({ {}, {}, 22, 18, 0 });
	AddBoneSpikes(std::move(fx), 0);
}

void Lob(Point from, Point to, int flightMs, LobKind kind)
{
	TelemetryEffect("vfx", StrCat("Lob ", magic_enum::enum_name(kind)), to.x, to.y);
	if (!Enabled())
		return;
	LobFx fx;
	fx.from = TileCentre(from) + Vec { 0, -30 };
	fx.to = TileCentre(to);
	fx.life = static_cast<float>(std::max(flightMs, 100));
	fx.height = std::clamp(Length(fx.to - fx.from) * 0.45F, 40.F, 150.F);
	fx.spin = Random(8, 14) * (Random(0, 1) < 0.5F ? -1.F : 1.F);
	fx.kind = kind;
	Lobs.push_back(fx);
}

void AcidRain(Point tile, int radiusTiles, int fallMs)
{
	TelemetryEffect("vfx", "AcidRain", tile.x, tile.y);
	if (!Enabled())
		return;
	const Vec pos = TileCentre(tile);
	const float r = TileRadius * (static_cast<float>(std::max(radiusTiles, 1)) + 0.5F);
	const float fall = static_cast<float>(std::max(fallMs, 150));
	// A sickly cloud gathers overhead and the acid pours out of it.
	AddRing(pos + Vec { 0, -170 }, r * 0.5F, r * 0.85F, fall + 900, 0, { 50, 74, 18 }, 0.4F, true, false, true, 0.2F);
	Spray(pos + Vec { 0, -170 }, Scaled(10 * radiusTiles), 5, 30, fall + 400, fall + 1200, Shape::Puff, { 96, 132, 40 }, { 46, 64, 20 }, 20, 44, 0, 8, 0, 0.6F, 0.4F);
	const Colours venom = ColoursOf(Element::Poison);
	for (int i = Scaled(26 * radiusTiles); i > 0; i--) {
		Particle p;
		const float angle = Random(0, 2 * Pi);
		const float d = std::sqrt(Random(0, 1)) * r;
		p.pos = pos + Vec { std::cos(angle) * d, std::sin(angle) * d * 0.5F };
		p.life = fall * Random(0.7F, 1.6F);
		p.z = 170 * std::min(p.life / fall, 1.F);
		p.vz = -p.z / (p.life / 1000);
		p.life += 60;
		p.size0 = 2.4F;
		p.size1 = 1.8F;
		p.c0 = venom.core;
		p.c1 = venom.mid;
		p.shape = Shape::Dot;
		AddParticle(p);
	}
}

void EndKeyed(uint32_t key)
{
	if (key == 0)
		return;
	for (IceSpikeFx &fx : IceSpikes) {
		if (fx.key != key)
			continue;
		fx.key = 0;
		if (!fx.erupted)
			fx.life = fx.age;
		else if (!fx.shattered) {
			// It breaks now, and is gone as long after as it would have been after its time.
			const float tail = fx.life - fx.wait - fx.stand;
			fx.stand = std::max(fx.age - fx.wait, 0.F);
			fx.life = std::min(fx.life, fx.wait + fx.stand + tail);
		}
	}
	for (MiasmaFx &fx : Miasmas) {
		if (fx.key != key)
			continue;
		fx.key = 0;
		fx.life = std::min(fx.life, fx.age + MiasmaFadeMs);
	}
}

void Slam(Point tile, int radiusTiles, Element element)
{
	TelemetryEffect("vfx", StrCat("Slam ", magic_enum::enum_name(element)), tile.x, tile.y);
	if (!Enabled())
		return;
	const Vec pos = TileCentre(tile);
	const float r = TileRadius * std::max(radiusTiles, 1);
	const Colours c = ColoursOf(element);
	MarkStrike(pos, element, 1.5F + 0.5F * static_cast<float>(radiusTiles));
	AddRing(pos + Vec { 0, -10 }, 0, 34, 110, 0, { 255, 235, 200 }, 0.9F, true, false);
	AddRing(pos, 0, r * 1.1F, 260, 3, c.core, 1.F, false, true, false, 0.06F);
	AddRing(pos, 0, r * 1.25F, 420, 14, { 110, 95, 75 }, 0.45F, false, true, true);
	Spray(pos, Scaled(18), 80, 240, 600, 1000, Shape::Chunk, { 75, 62, 48 }, { 40, 34, 28 }, 3.5F, 3, 150, 320, 800, 0.4F, 1);
	Spray(pos, Scaled(14), 30, 110, 700, 1300, Shape::Puff, { 115, 100, 80 }, { 70, 60, 50 }, 10, 30, 10, 40, 0, 0.8F, 0.35F);
	AddCracks(pos, r * 0.9F, 5 + static_cast<int>(NextRandom() % 4), CrackGlow(element, c), 3500);
	// Chips of stone knocked out of the floor, bouncing and settling within the slam's reach.
	const int reach = std::clamp(radiusTiles, 1, 3);
	ThrowRubble(pos, static_cast<float>(reach), DebrisCount(static_cast<float>(4 + 2 * reach)));
	// Bone slams throw pale chips out of the cracks as well as the rock.
	if (element == Element::Bone)
		Spray(pos, Scaled(14), 60, 200, 600, 1000, Shape::Chunk, { 236, 228, 205 }, { 160, 146, 120 }, 2.5F, 2, 160, 320, 800, 0.4F, 1);
}

void Nova(Point tile, int radiusTiles, Element element)
{
	TelemetryEffect("vfx", StrCat("Nova ", magic_enum::enum_name(element)), tile.x, tile.y);
	if (!Enabled())
		return;
	const Vec pos = TileCentre(tile);
	const float r = TileRadius * std::max(radiusTiles, 1);
	const Colours c = ColoursOf(element);
	const bool blood = element == Element::Blood;
	MarkStrike(pos, element, 1.5F + 0.5F * static_cast<float>(radiusTiles));
	// A pulse at the hero, then a heavy wave rolls out over the floor: a dark body with a bright lip, a fainter one behind.
	AddRing(pos + Vec { 0, -16 }, 0, 30, 140, 0, c.core, 0.6F, true, false);
	AddRing(pos, 0, r * 1.15F, 450, 26, c.edge, 0.85F, false, true, true);
	AddRing(pos, 0, r * 1.1F, 400, 10, c.mid, 0.45F, false, true);
	AddRing(pos, 0, r * 1.1F, 360, 3, c.mid, 0.9F, false, true);
	AddRing(pos, 0, r * 0.8F, 560, 12, c.edge, 0.5F, false, true, true);
	// Flung low and fast to the edge of the wave: droplets of blood, or chips of bone.
	if (blood)
		Spray(pos, Scaled(44 * radiusTiles / 2.F), 160, 140 + 110 * radiusTiles, 450, 800, Shape::Chunk, { 170, 12, 14 }, { 70, 0, 0 }, 2.8F, 2, 60, 160, 700, 0.15F, 1);
	else if (element == Element::Poison)
		Spray(pos, Scaled(50 * radiusTiles / 2.F), 160, 140 + 110 * radiusTiles, 450, 800, Shape::Dot, c.core, c.edge, 2.6F, 1.4F, 60, 160, 700, 0.15F, 0.9F);
	else
		Spray(pos, Scaled(30 * radiusTiles / 2.F), 160, 140 + 110 * radiusTiles, 450, 800, Shape::Chunk, { 238, 230, 208 }, { 160, 146, 120 }, 2.4F, 2, 60, 160, 700, 0.15F, 1);
	Spray(pos, Scaled(10), 40, 40 + 40 * radiusTiles, 700, 1200, Shape::Puff, Mix(c.edge, c.mid, 0.4F), c.edge, 10, 30, 5, 25, 0, 0.8F, 0.35F);
	// It leaves its mark on the floor.
	if (blood)
		AddRing(pos, r * 0.4F, r * 0.9F, 3500, 0, { 70, 0, 0 }, 0.45F, true, true, true, 0.4F);
	if (element == Element::Poison) {
		AddRing(pos, r * 0.4F, r * 0.95F, 3500, 0, { 42, 62, 12 }, 0.45F, true, true, true, 0.4F);
		Spray(pos, Scaled(12 * radiusTiles), 30, 40 + 50 * radiusTiles, 900, 1500, Shape::Puff, { 128, 176, 48 }, { 58, 86, 22 }, 10, 28, 5, 20, -6, 0.6F, 0.3F);
	}
}

void Fissure(Point from, Point to, Element element)
{
	TelemetryEffect("vfx", StrCat("Fissure ", magic_enum::enum_name(element)), from.x, from.y);
	if (!Enabled())
		return;
	const Vec a = TileCentre(from);
	const Vec b = TileCentre(to);
	const Colours c = ColoursOf(element);
	const Rgb glow = CrackGlow(element, c);
	Crack crack;
	crack.pos = a;
	crack.life = 3500;
	crack.glow = glow;
	const Vec span = b - a;
	const float length = std::max(Length(span), 1.F);
	const int steps = std::max(3, static_cast<int>(length / 12));
	Vec at {};
	for (int i = 1; i <= steps; i++) {
		const float t = static_cast<float>(i) / steps;
		const Vec next = span * t + Vec { Random(-6, 6), Random(-3, 3) };
		crack.segments.push_back({ at, next });
		if (Random(0, 1) < 0.3F)
			crack.segments.push_back({ next, next + Vec { Random(-18, 18), Random(-9, 9) } });
		at = next;
	}
	AddCrack(std::move(crack));
	for (int i = 0; i <= steps; i += 2) {
		const Vec p = a + span * (static_cast<float>(i) / steps);
		Spray(p, Scaled(3), 20, 80, 500, 900, Shape::Chunk, { 75, 62, 48 }, { 40, 34, 28 }, 3, 3, 120, 260, 800, 0.4F, 1);
		Spray(p, Scaled(2), 10, 50, 600, 1100, Shape::Puff, { 115, 100, 80 }, { 70, 60, 50 }, 8, 22, 10, 30, 0, 0.8F, 0.3F);
	}
	// Where it ends, the ground breaks up: a few chips of stone.
	ThrowRubble(b, 0.8F, DebrisCount(3));
}

void Impact(Point tile, Element element, float size)
{
	TelemetryEffect("vfx", StrCat("Impact ", magic_enum::enum_name(element)), tile.x, tile.y);
	if (!Enabled())
		return;
	ImpactAt(TileCentre(tile), element, size);
}

void Sparks(Point tile, Element element, float size)
{
	TelemetryEffect("vfx", StrCat("Sparks ", magic_enum::enum_name(element)), tile.x, tile.y);
	if (!Enabled())
		return;
	SparksAt(TileCentre(tile), element, size);
}

void Volley(Point from, Point toward, int arrows, bool feathers)
{
	TelemetryEffect("vfx", StrCat("Volley ", arrows), from.x, from.y);
	if (!Enabled())
		return;
	const Vec bow = TileCentre(from) + Vec { 0, -36 };
	const Vec d = TileCentre(toward) - TileCentre(from);
	const float length = Length(d);
	const Vec dir = length > 0.01F ? d * (1 / length) : Vec { 1, 0 };
	// The bowstring's snap: a small pale flash just ahead of the bow.
	AddRing(bow + dir * 14, 0, 9, 70, 0, { 245, 240, 225 }, 0.45F, true, false);
	// Ghostly shafts fanning out ahead, so one loosing reads as a hail of arrows (Curtis 2026-10-20).
	for (int i = 0; i < arrows; i++) {
		const float spread = arrows > 1 ? Random(-0.22F, 0.22F) : 0.F;
		const float c = std::cos(spread);
		const float s = std::sin(spread);
		const Vec way { dir.x * c - dir.y * s, dir.x * s + dir.y * c };
		Particle p;
		p.pos = bow + way * Random(10, 24);
		p.vel = way * Random(520, 760);
		p.life = Random(110, 170);
		p.shape = Shape::Streak;
		p.c0 = { 255, 248, 230 };
		p.c1 = { 170, 150, 120 };
		p.size0 = 1.6F;
		p.size1 = 0.6F;
		p.drag = 1.5F;
		p.alpha = 0.65F;
		AddParticle(p);
	}
	if (!feathers)
		return;
	// A few white fletching flecks shed off the string, drifting down.
	for (int i = 0; i < 4; i++) {
		Particle p;
		p.pos = bow + dir * Random(4, 12) + Vec { Random(-4, 4), Random(-3, 3) };
		p.vel = dir * Random(30, 70) + Vec { Random(-25, 25), Random(-10, 10) };
		p.vz = Random(10, 40);
		p.gravity = 90;
		p.drag = 2.5F;
		p.life = Random(380, 620);
		p.shape = Shape::Shard;
		p.c0 = { 250, 248, 240 };
		p.c1 = { 175, 165, 150 };
		p.size0 = 2.6F;
		p.size1 = 1.6F;
		p.alpha = 0.6F;
		AddParticle(p);
	}
}

void Cut(Point tile, Element element)
{
	TelemetryEffect("vfx", StrCat("Cut ", magic_enum::enum_name(element)), tile.x, tile.y);
	if (!Enabled())
		return;
	// Steel biting into a body: a dull flash, a few short sparks off the edge and a spatter of blood.
	const Vec pos = TileCentre(tile) + Vec { 0, -16 };
	AddRing(pos, 0, 10, 70, 0, { 235, 225, 210 }, 0.35F, true, false);
	Spray(pos, Scaled(5), 80, 220, 70, 160, Shape::Streak, { 255, 225, 170 }, { 200, 120, 50 }, 1.2F, 0.4F, 30, 120, 500, 2.F, 0.8F);
	Spray(pos, Scaled(7), 40, 130, 300, 550, Shape::Chunk, { 110, 8, 8 }, { 45, 0, 0 }, 1.2F, 0.8F, 60, 160, 700, 0.6F, 0.9F);
	// Steel biting into an armoured monster strikes a few sparks that bounce off the floor.
	if (ArmouredAt(tile))
		ThrowSparks(TileCentre(tile), DebrisCount(4));
	if (element == Element::Physical)
		return;
	// The weapon's added element is only a faint touch on the wound (Curtis 2026-10-22: lightning on his staff was "far
	// too in-your-face"): a dim glow and a few small sparks of it, never a burst.
	const Colours c = ColoursOf(element);
	AddRing(pos, 0, 9, 130, 0, c.mid, 0.25F, true, false);
	switch (element) {
	case Element::Lightning:
		for (int i = 0; i < 2; i++) {
			const float angle = Random(0, 2 * Pi);
			const float length = Random(7, 13);
			AddBolt(pos, pos + Vec { std::cos(angle) * length, std::sin(angle) * length * 0.7F }, Random(70, 110), 0.9F, c);
		}
		break;
	case Element::Fire:
		Spray(pos, Scaled(4), 10, 40, 300, 520, Shape::Dot, c.mid, c.edge, 1.3F, 0.3F, 20, 60, -30, 1.5F, 0.6F);
		break;
	default:
		Spray(pos, Scaled(3), 30, 80, 200, 360, Shape::Shard, c.core, c.mid, 2.F, 1.F, 20, 70, 300, 1.F, 0.5F);
		break;
	}
}

void ThornsHit(const Monster &monster)
{
	const Point tile = monster.position.tile;
	TelemetryEffect("vfx", "ThornsHit", tile.x, tile.y);
	if (!Enabled())
		return;
	// One burst a monster now and then, and only so many at once: a crowd hitting the hero stays readable.
	const size_t id = monster.getId();
	if (id >= ThornsReadyAt.size() || AmbientTime < ThornsReadyAt[id] || ThornBursts.size() >= MaxThornBursts)
		return;
	ThornsReadyAt[id] = AmbientTime + static_cast<float>(ThornsCueGapMs);
	float height = 72;
	if (monster.animInfo.sprites)
		height = std::min(static_cast<float>(monster.animInfo.currentSprite().height()), 128.F);
	ThornsFx fx;
	// The spikes come out of the middle of its body.
	fx.body = TileCentre(tile) - Vec { 0, height * 0.4F };
	fx.scale = std::clamp(height / 80.F, 0.8F, 1.4F);
	fx.life = ThornsLifeMs;
	// Long and short spikes in turn, all the way round, a little uneven so no two bursts look the same.
	constexpr int Spikes = 9;
	const float turn = Random(0, 2 * Pi);
	for (int i = 0; i < Spikes; i++) {
		const float angle = turn + 2 * Pi * static_cast<float>(i) / Spikes + Random(-0.2F, 0.2F);
		ThornSpike spike;
		// Flattened a little, as the floor is.
		const Vec way { std::cos(angle), std::sin(angle) * 0.8F };
		spike.dir = way * (1 / Length(way));
		spike.length = Random(17, 25) * (i % 2 == 0 ? 1.F : 0.65F) * Length(way);
		spike.width = Random(4.5F, 6.F);
		spike.delay = Random(0, 35);
		fx.spikes.push_back(spike);
	}
	// A few red splinters snap off the points.
	for (int i = 0; i < Scaled(4); i++) {
		const float angle = Random(0, 2 * Pi);
		Particle p;
		p.pos = TileCentre(tile);
		p.z = height * 0.4F;
		p.vel = Vec { std::cos(angle), std::sin(angle) * 0.5F } * Random(90, 170);
		p.vz = Random(20, 80);
		p.gravity = 400;
		p.drag = 2.5F;
		p.life = Random(160, 260);
		p.size0 = 3;
		p.size1 = 1.5F;
		p.c0 = { 220, 40, 36 };
		p.c1 = { 90, 8, 12 };
		p.alpha = 0.7F;
		p.shape = Shape::Shard;
		AddParticle(p);
	}
	ThornBursts.push_back(std::move(fx));
}

void Arc(Point from, Point to, Element element)
{
	TelemetryEffect("vfx", StrCat("Arc ", magic_enum::enum_name(element)), from.x, from.y);
	if (!Enabled())
		return;
	AddBolt(TileCentre(from) + Vec { 0, -30 }, TileCentre(to) + Vec { 0, -30 }, 220, 3, ColoursOf(element));
}

void HookChain(Point from, Point to, bool thrown)
{
	TelemetryEffect("vfx", thrown ? "HookChain thrown" : "HookChain", from.x, from.y);
	if (!Enabled())
		return;
	const Vec a = TileCentre(from);
	const Vec b = TileCentre(to);
	const Vec span = b - a;
	const float length = Length(span);
	if (length < 1)
		return;
	// Links of dark iron every few pixels, big and small in turn, with a dull shine on every fourth; a thrown chain sags
	// in the middle, a dragging one is taut. Each lasts a little over a game tick, so the redrawn chain never flickers.
	constexpr float Waist = 30;
	const float sag = thrown ? 12.F : 2.F;
	const float life = thrown ? 220.F : 75.F;
	const int links = std::max(2, static_cast<int>(length / 6));
	for (int i = 0; i <= links; i++) {
		const float t = static_cast<float>(i) / static_cast<float>(links);
		Particle p;
		p.pos = a + span * t;
		p.z = Waist - sag * 4 * t * (1 - t);
		p.life = life;
		p.size0 = p.size1 = (i % 2 == 0) ? 2.8F : 2.F;
		p.c0 = { 96, 92, 88 };
		p.c1 = { 58, 55, 52 };
		p.shape = Shape::Chunk;
		AddParticle(p);
		if (i % 4 == 0) {
			Particle shine = p;
			shine.shape = Shape::Dot;
			shine.size0 = shine.size1 = 1.6F;
			shine.c0 = shine.c1 = { 210, 200, 185 };
			shine.alpha = 0.3F;
			AddParticle(shine);
		}
	}
	if (!thrown)
		return;
	// The hook bites: a dull flash of iron and a spatter of blood off the far end.
	const Vec bite = b + Vec { 0, -Waist };
	AddRing(bite, 0, 12, 90, 0, { 220, 205, 190 }, 0.35F, true, false);
	Spray(bite, Scaled(8), 50, 150, 300, 550, Shape::Chunk, { 120, 10, 10 }, { 50, 0, 0 }, 1.4F, 0.9F, 60, 160, 700, 0.6F, 0.9F);
}

void SkyStrike(Point tile, Element element)
{
	TelemetryEffect("vfx", StrCat("SkyStrike ", magic_enum::enum_name(element)), tile.x, tile.y);
	if (!Enabled())
		return;
	const Vec pos = TileCentre(tile);
	const Colours c = ColoursOf(element);
	AddBolt(pos + Vec { Random(-30, 30), -300 }, pos, 260, 4, c);
	AddBolt(pos + Vec { Random(-60, 60), -280 }, pos + Vec { Random(-10, 10), -40 }, 180, 2, c);
	ImpactAt(pos, element, 1.2F);
}

namespace {

/** @brief Gives a sweep its weapon's added element, to flicker faintly along its edge (see DrawSweeps). */
void Imbue(Sweep &sweep, Element imbued)
{
	sweep.imbued = imbued;
	sweep.seed = NextRandom() | 1;
}

} // namespace

void Swing(Point from, Point toward, Element element, bool wide, bool heavy, Element imbued)
{
	TelemetryEffect("vfx", StrCat("Swing ", magic_enum::enum_name(element)), from.x, from.y);
	if (!Enabled())
		return;
	const Vec pos = TileCentre(from);
	const Vec d = TileCentre(toward) - pos;
	Sweep sweep;
	sweep.pos = pos + Vec { 0, -40 };
	sweep.facing = std::atan2(d.y * 2, d.x);
	// A heavy weapon's arc is shorter and thicker; a cleave sweeps wide.
	sweep.span = (wide ? Pi * 0.8F : Pi * 0.5F) * (heavy ? 0.8F : 1.F);
	sweep.radius = TileRadius * (wide ? 1.5F : 1.25F);
	sweep.life = heavy ? 240 : 190;
	sweep.colours = ColoursOf(element);
	sweep.element = element;
	sweep.heavy = heavy;
	Imbue(sweep, imbued);
	AddSweep(sweep);
}

namespace {

/** @brief The level angle from one tile towards another, as a sweep's facing. */
float FacingBetween(Point from, Point toward)
{
	const Vec d = TileCentre(toward) - TileCentre(from);
	return std::atan2(d.y * 2, d.x);
}

/** @brief A blade brought down from overhead onto the tile in front, from just behind the head to the floor. */
void AddChop(Point from, Point toward, Element element, bool heavy, float radiusScale, Element imbued)
{
	Sweep sweep;
	sweep.kind = SweepKind::Chop;
	sweep.facing = FacingBetween(from, toward);
	// Pivoting a little in front of the hero, so the blade comes down on the tile in front.
	sweep.pos = TileCentre(from) + Vec { std::cos(sweep.facing) * 16, std::sin(sweep.facing) * 8 - 44 };
	sweep.span = Pi * 1.15F;
	sweep.radius = TileRadius * 1.3F * radiusScale;
	sweep.life = heavy ? 250 : 200;
	sweep.colours = ColoursOf(element);
	sweep.element = element;
	sweep.heavy = heavy;
	Imbue(sweep, imbued);
	AddSweep(sweep);
}

/** @brief The thud of a heavy blow landing on the floor: a dull ring, grit and a puff of dust. */
void Thud(Vec pos, float size)
{
	AddRing(pos, 0, TileRadius * 0.9F * size, 260, 6 * size, { 120, 100, 80 }, 0.45F, false, true, true);
	Spray(pos, Scaled(6 * size), 50, 150, 450, 800, Shape::Chunk, { 70, 58, 45 }, { 40, 34, 28 }, 2.5F, 2, 90, 200, 700, 0.5F, 1);
	Spray(pos, Scaled(6 * size), 15, 60, 600, 1000, Shape::Puff, { 115, 100, 80 }, { 70, 60, 50 }, 7 * size, 18 * size, 10, 30, 0, 0.8F, 0.3F);
}

} // namespace

void SwingAs(Point from, Point toward, Element element, SwingStyle style, bool heavy, Element imbued)
{
	TelemetryEffect("vfx", StrCat("SwingAs ", magic_enum::enum_name(style), " ", magic_enum::enum_name(element)), from.x, from.y);
	if (!Enabled())
		return;
	switch (style) {
	case SwingStyle::Slash:
	case SwingStyle::Backhand: {
		Sweep sweep;
		sweep.pos = TileCentre(from) + Vec { 0, -40 };
		sweep.facing = FacingBetween(from, toward);
		sweep.span = Pi * 0.6F * (heavy ? 0.8F : 1.F);
		sweep.radius = TileRadius * 1.3F;
		sweep.life = heavy ? 240 : 190;
		sweep.colours = ColoursOf(element);
		sweep.element = element;
		sweep.heavy = heavy;
		// A blade cuts down across the hero from over his right shoulder, as his attack animation swings it; a heavy
		// staff sweeps level.
		sweep.tilt = heavy ? 0.F : 10.F;
		// The backhand comes back the other way, a little higher and slanting the other way, so the two cuts cross.
		if (style == SwingStyle::Backhand) {
			sweep.reverse = true;
			sweep.tilt = -sweep.tilt;
			sweep.pos.y -= 8;
		}
		Imbue(sweep, imbued);
		AddSweep(sweep);
		break;
	}
	case SwingStyle::Chop:
		AddChop(from, toward, element, heavy, 1.F, imbued);
		Thud(TileCentre(toward), heavy ? 0.8F : 0.6F);
		break;
	case SwingStyle::Jab: {
		// A fist or a shield punched straight out from the hero's right side: a few quick streaks of air, no smear.
		const float facing = FacingBetween(from, toward);
		const Vec ahead { std::cos(facing), std::sin(facing) * 0.5F };
		const Vec fist = OnGround(TileCentre(from), 10, facing + Pi / 2) + Vec { 0, -38 };
		for (int i = 0; i < 3; i++) {
			Particle p;
			p.pos = fist + ahead * Random(6, 14) + Vec { Random(-3, 3), Random(-4, 4) };
			p.vel = ahead * Random(420, 560);
			p.drag = 4.F;
			p.life = Random(90, 130);
			p.shape = Shape::Streak;
			p.c0 = { 245, 240, 230 };
			p.c1 = { 150, 140, 125 };
			p.size0 = 1.2F;
			p.size1 = 0.4F;
			p.alpha = 0.45F;
			AddParticle(p);
		}
		break;
	}
	}
}

void Cleave(Point from, Point toward, Element element, bool chop, Element imbued)
{
	TelemetryEffect("vfx", StrCat("Cleave ", magic_enum::enum_name(element)), from.x, from.y);
	if (!Enabled())
		return;
	const Vec pos = TileCentre(from);
	const float facing = FacingBetween(from, toward);
	const Colours c = ColoursOf(element);
	const bool elemental = element != Element::Physical;
	const Rgb spark = elemental ? c.core : Rgb { 255, 240, 200 };
	const Rgb sparkEdge = elemental ? c.mid : Rgb { 255, 170, 80 };
	float delay = 0;
	if (chop) {
		// The axe comes down on the target first; the slice bursts out of the blow to both sides.
		AddChop(from, toward, element, true, 1.1F, imbued);
		Thud(TileCentre(toward), 1.F);
		delay = 70;
	}
	// One long, heavy crescent reaching well past the enemies on either side, and a fainter one trailing inside it.
	for (int layer = 0; layer < 2; layer++) {
		Sweep sweep;
		sweep.pos = pos + Vec { 0, layer == 0 ? -36.F : -30.F };
		sweep.facing = facing;
		sweep.span = Pi * (layer == 0 ? 1.1F : 0.95F);
		sweep.radius = TileRadius * (layer == 0 ? 2.F : 1.45F);
		sweep.life = layer == 0 ? 300 : 260;
		sweep.age = -(delay + layer * 35.F);
		sweep.colours = c;
		sweep.element = element;
		sweep.heavy = true;
		sweep.thickness = layer == 0 ? 0.34F : 0.3F;
		sweep.alpha = layer == 0 ? 1.F : 0.5F;
		if (layer == 0)
			Imbue(sweep, imbued);
		AddSweep(sweep);
	}
	// Sparks thrown off the edge as it passes through each enemy, and a scuff of dust along the floor under it.
	for (int i = 0; i < 5; i++) {
		const float angle = facing - Pi * 0.45F + Pi * 0.9F * (static_cast<float>(i) / 4);
		const Vec edge = OnGround(pos, TileRadius * 1.5F, angle);
		Spray(edge + Vec { 0, -22 }, Scaled(5), 90, 240, 100, 240, Shape::Streak, spark, sparkEdge, 1.5F, 0.5F, 30, 120, 400, 1.5F, 1);
		Spray(OnGround(pos, TileRadius * 1.2F, angle), Scaled(2), 20, 70, 500, 900, Shape::Puff, { 115, 100, 80 }, { 70, 60, 50 }, 6, 16, 5, 20, 0, 0.8F, 0.25F);
	}
}

void Whirl(Point tile, int radiusTiles, Element element, bool staff, Element imbued)
{
	TelemetryEffect("vfx", StrCat(staff ? "Whirl staff " : "Whirl ", magic_enum::enum_name(element)), tile.x, tile.y);
	if (!Enabled())
		return;
	const Vec pos = TileCentre(tile);
	const float r = TileRadius * (std::max(radiusTiles, 1) + 0.35F);
	const Colours c = ColoursOf(element);
	const float start = Random(0, 2 * Pi);
	if (staff) {
		// Both ends of the staff sweep round, half a turn apart: two shorter, thicker smears of wood rather than one
		// steel blade, a little inside the reach of its far end, and a faint echo of them lower down.
		for (int layer = 0; layer < 3; layer++) {
			const bool end = layer < 2;
			Sweep sweep;
			sweep.kind = SweepKind::Spin;
			sweep.pos = pos + Vec { 0, end ? -34.F : -20.F };
			sweep.facing = start + (layer == 1 ? Pi : 0) + (end ? 0 : 0.5F);
			sweep.span = Pi * (end ? 0.8F : 1.1F);
			sweep.radius = r * (end ? 0.72F : 0.55F);
			sweep.turns = 1.75F;
			sweep.life = end ? 600 : 520;
			sweep.age = end ? 0 : -60.F;
			sweep.colours = c;
			sweep.element = element;
			sweep.heavy = true;
			sweep.thickness = end ? 0.36F : 0.3F;
			sweep.alpha = end ? 1.F : 0.4F;
			sweep.blunt = true;
			if (end)
				Imbue(sweep, imbued);
			AddSweep(sweep);
		}
	} else {
		// The blade spinning round at waist height, with fainter echoes of it above and below.
		for (int layer = 0; layer < 3; layer++) {
			Sweep sweep;
			sweep.kind = SweepKind::Spin;
			sweep.pos = pos + Vec { 0, -30.F - 14.F * (layer - 1) };
			sweep.facing = start + layer * 0.7F;
			sweep.span = Pi * 1.2F;
			sweep.radius = r * (layer == 1 ? 1.F : 0.8F);
			sweep.turns = layer == 1 ? 2.F : 1.6F;
			sweep.life = layer == 1 ? 620 : 540;
			sweep.age = layer == 1 ? 0 : -40.F * layer;
			sweep.colours = c;
			sweep.element = element;
			sweep.heavy = false;
			sweep.thickness = 0.3F;
			sweep.alpha = layer == 1 ? 1.F : 0.45F;
			if (layer == 1)
				Imbue(sweep, imbued);
			AddSweep(sweep);
		}
	}
	// A funnel of wind: pale streaks whipped round and up, the same way the blade turns.
	for (int i = Scaled(staff ? 56.F : 46.F); i > 0; i--) {
		const float angle = Random(0, 2 * Pi);
		const float radius = r * Random(0.35F, 1.15F);
		Particle p;
		p.pos = pos + Vec { std::cos(angle) * radius, std::sin(angle) * radius * 0.5F };
		p.vel = Vec { std::sin(angle), -std::cos(angle) * 0.5F } * Random(240, 420) + Vec { -std::cos(angle), -std::sin(angle) * 0.5F } * Random(20, 60);
		p.z = Random(4, 50);
		p.vz = Random(40, 150);
		p.gravity = -40;
		p.drag = 1.4F;
		p.life = Random(240, 520);
		p.shape = Shape::Streak;
		p.c0 = element != Element::Physical ? c.core : Rgb { 240, 238, 230 };
		p.c1 = element != Element::Physical ? c.edge : Rgb { 140, 132, 120 };
		p.size0 = 1.5F;
		p.size1 = 0.4F;
		p.alpha = 0.5F;
		AddParticle(p);
	}
	// Dust dragged up off the floor in a ring, and grit flung out of it.
	AddRing(pos, r * 0.3F, r * 1.35F, 600, 12, { 120, 105, 85 }, 0.4F, false, true, true);
	Spray(pos, Scaled(16), 40, 140, 600, 1100, Shape::Puff, { 125, 110, 90 }, { 70, 60, 50 }, 10, 26, 10, 40, 0, 0.8F, 0.3F);
	Spray(pos, Scaled(10), 140, 300, 300, 600, Shape::Chunk, { 80, 68, 52 }, { 40, 34, 28 }, 2.5F, 2, 60, 160, 600, 0.6F, 1);
}

void LevelUp(Point tile)
{
	TelemetryEffect("vfx", "LevelUp", tile.x, tile.y);
	if (!Enabled())
		return;
	const Vec pos = TileCentre(tile);
	const Colours hell { { 255, 246, 220 }, { 255, 140, 35 }, { 175, 18, 8 } };
	const Colours blood { { 255, 205, 185 }, { 225, 30, 20 }, { 90, 0, 0 } };
	// A flash that whites the hero out.
	AddRing(pos + Vec { 0, -40 }, 0, 75, 140, 0, hell.core, 0.7F, true, false);
	// The pillar of hellfire, and a thinner crimson one inside it that outlasts it.
	Beams.push_back({ pos, 0, 1400, 560, 30, hell });
	Beams.push_back({ pos, 0, 1800, 640, 12, blood });
	// A circle of thorns, a pentagram and runes written into the floor under them, which then burn away.
	RitualFx ritual;
	ritual.pos = pos;
	ritual.radius = TileRadius * 3.2F;
	ritual.life = RitualBurnStart + RitualBurnMs + RitualScorchMs;
	ritual.colours = hell;
	ritual.seed = NextRandom() | 1;
	// Fifteen different runes, in a random order.
	std::array<uint8_t, RuneCount> pool;
	for (size_t i = 0; i < pool.size(); i++)
		pool[i] = static_cast<uint8_t>(i);
	for (size_t i = 0; i < ritual.runes.size(); i++) {
		std::swap(pool[i], pool[i + NextRandom() % (pool.size() - i)]);
		ritual.runes[i] = pool[i];
	}
	Rituals.push_back(ritual);
	// Shockwaves rolling out across the floor.
	AddRing(pos, 0, TileRadius * 7, 700, 6, hell.mid, 1, false, true, false, 0.02F);
	AddRing(pos, 0, TileRadius * 5, 950, 18, blood.mid, 0.5F, false, true);
	AddRing(pos, TileRadius, TileRadius * 3.5F, 850, 0, hell.edge, 0.45F, true, true);
	AddCracks(pos, TileRadius * 1.4F, 6, hell.mid, 1600);
	// A fountain of embers raining back down, and sparks blown out along the ground.
	Spray(pos + Vec { 0, -10 }, Scaled(150), 30, 250, 1000, 1900, Shape::Streak, hell.core, hell.edge, 2.6F, 0.6F, 280, 680, 520, 0.8F, 1);
	Spray(pos, Scaled(70), 160, 440, 400, 900, Shape::Streak, hell.core, blood.mid, 2, 0.5F, 30, 140, 300, 1.5F, 1);
	// Souls rising up the pillar.
	for (int i = Scaled(36); i > 0; i--) {
		Particle p;
		p.pos = pos + Vec { Random(-16, 16), Random(-8, 8) };
		p.vel = { Random(-12, 12), 0 };
		p.vz = Random(180, 520);
		p.gravity = -80;
		p.life = Random(900, 1700);
		p.size0 = 3.2F;
		p.size1 = 0.4F;
		p.c0 = hell.core;
		p.c1 = blood.mid;
		p.shape = Shape::Dot;
		AddParticle(p);
	}
	ShakeCamera(ShakeStrength::Heavy, 8);
}

void Showcase(Point tile)
{
	if (!Enabled())
		return;
	Sigil(tile + Displacement { 3, -1 }, 2, 2000, Element::Arcane);
	Slam(tile + Displacement { -2, 2 }, 2, Element::Physical);
	SkyStrike(tile + Displacement { 2, 3 }, Element::Lightning);
	Impact(tile + Displacement { -3, -2 }, Element::Fire, 1.3F);
	Impact(tile + Displacement { 4, 3 }, Element::Cold, 1.1F);
	Impact(tile + Displacement { -4, -4 }, Element::Chaos, 1.F);
	Fissure(tile + Displacement { 0, 1 }, tile + Displacement { 0, 6 }, Element::Physical);
	Swing(tile, tile + Displacement { 1, 1 }, Element::Fire, true);
	Arc(tile + Displacement { -4, 3 }, tile + Displacement { -1, 5 }, Element::Lightning);
	// The physics debris: the slam's and the fissure's rubble above, a bloody hit's drops, and sparks off steel.
	Impact(tile + Displacement { 3, -3 }, Element::Blood, 1.2F);
	SparksAt(TileCentre(tile + Displacement { -1, -3 }), Element::Physical, 0.8F);
	ThrowSparks(TileCentre(tile + Displacement { -1, -3 }), DebrisCount(6));
}

void SetCamera(Point viewTile, Displacement offset, bool zoom)
{
	CameraOrigin = TileCentre(viewTile) - Vec { static_cast<float>(offset.deltaX + 32), static_cast<float>(offset.deltaY - 16) };
	CameraScale = zoom ? 2.F : 1.F;
}

/** @brief Where a hero on this level is standing or about to stand. */
bool HeroSteppingOn(Point tile)
{
	for (const Player &player : Players) {
		if (!player.plractive || !player.isOnActiveLevel())
			continue;
		if (player.position.tile == tile || player.position.future == tile)
			return true;
	}
	return false;
}

/** @brief The cracks the red portal's heat breaks in the floor: jagged lines running out from under its seal, now and then splitting. */
std::vector<std::array<Vec, 2>> RedPortalCracks()
{
	std::vector<std::array<Vec, 2>> segments;
	constexpr int Count = 9;
	for (int b = 0; b < Count; b++) {
		const float heading = 2 * Pi * (static_cast<float>(b) + Random(0.2F, 0.8F)) / Count;
		float angle = heading;
		Vec at = Vec { std::cos(angle), std::sin(angle) * 0.5F } * (RedPortalSealRadius * 0.6F);
		float remaining = RedPortalSealRadius * Random(0.8F, 1.5F);
		while (remaining > 0) {
			const float step = Random(7, 13);
			// Wandering, but pulled back toward running straight out.
			angle += Random(-0.5F, 0.5F) + (heading - angle) * 0.35F;
			const Vec next = at + Vec { std::cos(angle) * step, std::sin(angle) * step * 0.5F };
			segments.push_back({ at, next });
			if (Random(0, 1) < 0.18F) {
				const float side = angle + (Random(0, 1) < 0.5F ? 0.85F : -0.85F);
				segments.push_back({ next, next + Vec { std::cos(side) * step * 1.3F, std::sin(side) * step * 0.65F } });
			}
			at = next;
			remaining -= step;
		}
	}
	return segments;
}

/** @brief Follows a town portal missile from frame to frame: starts its effect when it appears, notes a hero stepping in. */
void TrackPortal(const Missile &missile, bool newLevel)
{
	const Point tile = missile.position.tile;
	auto [it, inserted] = Portals.try_emplace(&missile);
	PortalFx &portal = it->second;
	portal.frame = ScanFrame;
	if (inserted) {
		portal.tile = tile;
		portal.pos = TileCentre(tile);
		portal.red = missile._mitype == MissileID::RedPortal;
		portal.seed = NextRandom() | 1;
		for (uint8_t &rune : portal.runes)
			rune = static_cast<uint8_t>(NextRandom() % RuneCount);
		portal.style = static_cast<uint8_t>(NextRandom() % 2);
		if (portal.red) {
			portal.cracks = RedPortalCracks();
			portal.beat = RedPortalPulseMs * 2;
		}
		// Frame group 0 is the classic swirl opening: a portal cast just now. Any other was already open (synced
		// from another level, loaded with a game), so it stands open from the start.
		const bool opening = missile.getFrameGroupRaw() == 0;
		portal.age = opening ? 0 : MetricsOf(portal).openMs;
		portal.torn = !opening;
		// A portal already open when the level appears, with the hero beside it: they just came through it.
		if (!opening && newLevel && MyPlayer != nullptr && MyPlayer->position.tile.WalkingDistance(tile) <= 2)
			portal.arrived = 0;
		TelemetryEffect("vfx", opening ? "Portal opens" : (portal.arrived >= 0 ? "Portal arrival" : "Portal open"), tile.x, tile.y);
	}
	if (!missile._miDrawFlag)
		portal.frame = ScanFrame - 1;
	portal.pullTarget = HeroSteppingOn(tile) ? 1.F : 0.F;
}

void ScanMissiles()
{
	if (!Enabled())
		return;
	const int level = (setlevel ? 1000 : 0) + currlevel * 16 + static_cast<int>(leveltype);
	const bool newLevel = level != LevelKey;
	if (newLevel) {
		Clear();
		LevelKey = level;
	}
	ScanFrame++;
	FrameGlows.clear();
	FrameComets.clear();
	for (const Missile &missile : Missiles) {
		if (IsAnyOf(missile._mitype, MissileID::TownPortal, MissileID::RedPortal)) {
			TrackPortal(missile, newLevel);
			continue;
		}
		// A weapon's added fire or lightning bursting where it strikes: the swing's flickers and the cut show it, faintly
		// (Curtis 2026-10-22: lightning on his staff was "far too in-your-face"), so it draws nothing of its own.
		if (missile._mitype == MissileID::WeaponExplosion)
			continue;
		const SkillLookScope skillLook(missile.poe2.skillKind, missile.poe2.skillId);
		if (IsSteelHit(missile)) {
			SeenBurst &seen = SeenBursts.try_emplace(&missile, SeenBurst { ScanFrame, false }).first->second;
			seen.frame = ScanFrame;
			if (missile._miDrawFlag && !seen.fired) {
				seen.fired = true;
				TelemetryEffect("steel hit", magic_enum::enum_name(missile._miAnimType), missile.position.tile.x, missile.position.tile.y);
				SteelHitAt(TileCentre(missile.position.tile));
				// Steel on an armoured monster strikes sparks that bounce off the floor.
				if (ArmouredAt(missile.position.tile))
					ThrowSparks(TileCentre(missile.position.tile), DebrisCount(3));
			}
			continue;
		}
		const SkillLook *styled = CurrentSkillLook();
		GraphicLook look = LookOf(missile._miAnimType);
		// A skill's bolt or burst on a borrowed graphic takes its skill's look: Bone Spear's and Bone Bolt's on a flare.
		if (missile.poe2.vfxElement >= 0 && (look.projectile || look.burst > 0))
			look.element = static_cast<Element>(missile.poe2.vfxElement);
		if (missile._mitype == MissileID::VisualEffect && look.projectile) {
			// A projectile's graphic standing still is a hit flash (steel on steel): sparks, not a flying glow.
			// Once per missile, even if it blinks out of sight and back (else the flash repeats endlessly).
			SeenBurst &seen = SeenBursts.try_emplace(&missile, SeenBurst { ScanFrame, false }).first->second;
			seen.frame = ScanFrame;
			if (missile._miDrawFlag && !seen.fired) {
				seen.fired = true;
				TelemetryEffect("hit flash", magic_enum::enum_name(missile._miAnimType), missile.position.tile.x, missile.position.tile.y);
				SparksAt(TileCentre(missile.position.tile), look.element, 0.8F);
			}
			continue;
		}
		const float scale = CasterScale(missile) * (missile.poe2.look == 1 ? 0.6F : (missile.poe2.look == 2 ? 1.5F : 1.F));
		if (look.burst > 0) {
			SeenBurst &seen = SeenBursts.try_emplace(&missile, SeenBurst { ScanFrame, false }).first->second;
			seen.frame = ScanFrame;
			if (missile._miDrawFlag && !seen.fired) {
				seen.fired = true;
				TelemetryEffect("burst", StrCat(magic_enum::enum_name(missile._mitype), " ", magic_enum::enum_name(missile._miAnimType)), missile.position.tile.x, missile.position.tile.y);
				ImpactAt(TileCentre(missile.position.tile), look.element, look.burst * scale);
			}
			continue;
		}
		if (!look.projectile || !missile._miDrawFlag)
			continue;
		const bool isArrow = IsArrowGraphic(missile._miAnimType);
		const Vec head = HeadOf(missile);
		Trail &trail = Trails[&missile];
		if (trail.frame == 0) {
			trail.element = look.element;
			trail.arrow = isArrow;
			trail.style = StyleOf(missile._mitype);
			trail.scale = scale;
			trail.skillKind = missile.poe2.skillKind;
			trail.skillId = missile.poe2.skillId;
		}
		trail.frame = ScanFrame;
		if (trail.count == 0 || Length(head - trail.points[0]) > 1.5F) {
			std::move_backward(trail.points.begin(), trail.points.end() - 1, trail.points.end());
			trail.points[0] = head;
			trail.count = std::min<int>(trail.count + 1, static_cast<int>(trail.points.size()));
		}
		const bool arrow = missile._miAnimType == MissileGraphicID::Arrow;
		const bool small = missile.poe2.look == 1;
		// A charged bolt's light crackles with it rather than glowing steadily round a ball.
		const bool bolt = missile._miAnimType == MissileGraphicID::ChargedBolt;
		// Arcing Sparks fires the same missile; it gets its own small, quick, violet sparks (Curtis 2026-10-23).
		const bool sparks = IsArcingSpark(missile);
		const Colours c = sparks ? ArcingSparkColours() : ColoursOf(look.element);
		const uint32_t seed = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&missile) >> 4);
		const float crackle = bolt ? 0.55F + 0.45F * SmoothNoise(seed, AmbientTime * (sparks ? 0.08F : 0.03F)) : 1.F;
		if (!trail.arrow) {
			const Vec velocity { static_cast<float>(missile.position.velocity.deltaX), static_cast<float>(missile.position.velocity.deltaY) };
			const float speed = Length(velocity);
			const Vec dir = speed > 0.001F ? velocity * (1 / speed) : Vec { 1, 0 };
			Comet &comet = FrameComets.emplace_back(Comet { head, dir, look.element, scale * (styled != nullptr ? styled->size : 1.F), small, seed });
			comet.bolt = bolt && !sparks;
			comet.sparks = sparks;
			comet.colours = styled != nullptr ? Tinted(c, *styled) : c;
			comet.brightness = styled != nullptr ? styled->brightness : 1.F;
			comet.speed = styled != nullptr ? std::max(styled->speed, 0.1F) : 1.F;
			comet.still = speed <= 0.001F;
			comet.lift = missile._miAnimWidth / 2.F - 16;
			comet.path = trail.points;
			comet.pathCount = trail.count;
		}
		const size_t firstGlow = FrameGlows.size();
		Ring glow;
		glow.pos = head;
		glow.r0 = glow.r1 = (arrow ? 6.F : (sparks ? 8.F : (bolt ? 16.F : 20.F))) * scale;
		glow.life = 1;
		glow.width = 0;
		glow.colour = c.mid;
		glow.alpha = (arrow ? 0.45F : (sparks ? 0.25F * crackle : (bolt ? 0.32F * crackle : 0.7F))) * std::min(scale, 1.F);
		glow.disc = true;
		glow.ground = false;
		// Bone doesn't burn: only a faint pale light round the shard, no white-hot heart (DrawBoneShard draws its body).
		const bool bone = look.element == Element::Bone;
		if (bone)
			glow.alpha *= 0.2F;
		FrameGlows.push_back(glow);
		if (arrow && look.element == Element::Poison) {
			// A bead of venom bright on the poison arrow's head, where its glow is.
			glow.r0 = glow.r1 = 3 * scale;
			glow.colour = c.core;
			glow.alpha = 0.6F * std::min(scale, 1.F);
			FrameGlows.push_back(glow);
		}
		if (trail.style == TrailStyle::Orb && !small) {
			// The orb throbs.
			glow.r0 = glow.r1 = 30 * scale * (1 + 0.3F * std::sin(AmbientTime * 0.018F + head.x * 0.05F));
			glow.alpha = 0.3F;
			FrameGlows.push_back(glow);
		}
		if (!arrow) {
			// A white-hot heart; a bolt has no ball at its head, only its crackling filament (see DrawLightningBolt).
			if (!bolt && !bone) {
				glow.r0 = glow.r1 = 7 * scale;
				glow.colour = c.core;
				glow.alpha = 1;
				FrameGlows.push_back(glow);
			}
			// The light the projectile throws on the floor beneath it.
			glow.pos = MissileCentre(missile) + Vec { 0, missile._miAnimWidth / 2.F - 16 };
			glow.r0 = glow.r1 = TileRadius * (sparks ? 0.9F : 1.6F);
			glow.colour = c.mid;
			glow.alpha = (bone ? 0.08F : 0.22F) * crackle;
			glow.ground = true;
			FrameGlows.push_back(glow);
		}
		if (styled != nullptr) {
			for (size_t i = firstGlow; i < FrameGlows.size(); i++) {
				Ring &styledGlow = FrameGlows[i];
				styledGlow.r0 *= styled->size;
				styledGlow.r1 *= styled->size;
				styledGlow.alpha *= styled->brightness;
				styledGlow.colour = Tinted(styledGlow.colour, *styled);
			}
		}
	}
	std::erase_if(SeenBursts, [](const auto &entry) { return entry.second.frame != ScanFrame; });
	// An arrow that vanished hit something (or the wall): sparks where it stopped.
	for (const auto &[missile, trail] : Trails) {
		if (trail.frame != ScanFrame && trail.arrow && trail.count > 0)
			SparksAt(trail.points[0] + Vec { 0, 12 }, trail.element, 0.6F);
	}
	std::erase_if(Trails, [](const auto &entry) { return entry.second.frame != ScanFrame; });
	// A portal whose missile went folds shut.
	for (auto &[missile, portal] : Portals) {
		if (portal.frame != ScanFrame && portal.closing < 0) {
			portal.closing = 0;
			ClosingPortals.push_back(portal);
		}
	}
	std::erase_if(Portals, [](const auto &entry) { return entry.second.frame != ScanFrame; });
}

bool IsSteelHit(const Missile &missile)
{
	return missile._mitype == MissileID::VisualEffect && missile.poe2.vfxElement == static_cast<int8_t>(Element::Physical);
}

bool IsArcingSpark(const Missile &missile)
{
	return missile._miAnimType == MissileGraphicID::ChargedBolt
	    && (missile.poe2.look == ArcingSparkLook || SkillSlot { static_cast<SkillKind>(missile.poe2.skillKind), missile.poe2.skillId } == SkillSlot::ForAttack(WeaponSkill::Spark));
}

bool ReplacesSprite(const Missile &missile)
{
	if (!Enabled() || ScanFrame == 0 || ScanFrame - LastDrawnScan > 2)
		return false;
	// A blow of steel is the effects' pale flash alone, not the grey shatter it borrows.
	if (IsSteelHit(missile))
		return true;
	if (missile._mitype == MissileID::VisualEffect)
		return false;
	// The portals are drawn whole by the effects, and a weapon's added element shows only faintly on its swing and cut,
	// without its classic burst.
	if (IsAnyOf(missile._mitype, MissileID::TownPortal, MissileID::RedPortal, MissileID::WeaponExplosion))
		return true;
	// Arrows keep their sprite: the effects only streak and spark them.
	if (IsArrowGraphic(missile._miAnimType))
		return false;
	return LookOf(missile._miAnimType).projectile;
}

const std::vector<Point> &BurningCrossFlames()
{
	static const std::vector<Point> Flames = [] {
		std::vector<Point> flames;
		for (const CrossBeam &beam : CrossBeams) {
			const Displacement span = beam.to - beam.from;
			const int length = std::max(std::abs(span.deltaX), std::abs(span.deltaY));
			const int steps = std::max(length / CrossFlameSpacing, 1);
			for (int step = 0; step <= steps; step++) {
				const Point at = beam.from + Displacement { span.deltaX * step / steps, span.deltaY * step / steps };
				// Where the bar crosses the upright, the upright's flame is already there.
				if (&beam != &CrossBeams[0] && std::abs(at.x - CrossBeams[0].from.x) < 3)
					continue;
				flames.push_back(at);
			}
		}
		return flames;
	}();
	return Flames;
}

ClxSprite ObjectSprite(const Object &object)
{
	const ClxSprite current = object.currentSprite();
	if (!Enabled() || object._otype == OBJ_FLAMEHOLE || !IsFlameObject(object))
		return current;
	const ClxSpriteList list = *object._oAnimData;
	const uint32_t frames = object._oAnimLen > 0 ? std::min(object._oAnimLen, list.numSprites()) : list.numSprites();
	if (frames < 2)
		return current;
	const uint32_t seed = (static_cast<uint32_t>(object.position.x) * 73856093U) ^ (static_cast<uint32_t>(object.position.y) * 19349663U);
	// A candle holds one frame: its glow sways instead of the art stepping through a loop.
	if (IsCandle(object))
		return list[seed % frames];
	// A torch runs at 80% to 125% of its art's pace, from its own starting frame.
	const float msPerFrame = 50.F * static_cast<float>(std::max(object._oAnimDelay, 1));
	const float rate = 0.8F + (0.45F * static_cast<float>(seed % 1000) / 1000.F);
	return list[(static_cast<uint32_t>(AmbientTime * rate / msPerFrame) + seed) % frames];
}

void ScanWorld(const Surface &world)
{
	Emitters.clear();
	Halos.clear();
	QuestMarks.clear();
	LootBeams.clear();
	if (!Enabled() || world.w() <= 0 || world.h() <= 0)
		return;
	const View view { CameraOrigin, CameraOrigin + Vec { static_cast<float>(world.w()), static_cast<float>(world.h()) } * (1 / CameraScale) };
	ScanFlames(view);
	ScanStrongboxes(view);
	ScanFluids(world, view);
	ScanMonsters(view);
	ScanTowners(view);
	ScanLoot(view);
}

Colours PortalColours(const PortalFx &portal)
{
	// The red portal: ember orange, hellfire crimson, and a red so dark it is nearly black.
	if (portal.red)
		return { { 255, 160, 58 }, { 210, 26, 10 }, { 88, 3, 5 } };
	return { { 240, 248, 255 }, { 90, 160, 255 }, { 40, 40, 215 } };
}

/** @brief The summons: a column of light slamming down out of the sky onto the tile as the casting starts. */
void PortalSummons(const PortalFx &portal)
{
	const Colours c = PortalColours(portal);
	Beams.push_back({ portal.pos, 0, 900, 560, 26, c });
	AddRing(portal.pos, 0, TileRadius * 2.4F, 500, 4, c.mid, 0.8F, false, true, false, 0.02F);
	Spray(portal.pos, Scaled(40), 60, 220, 500, 900, Shape::Streak, c.core, c.edge, 1.8F, 0.4F, 40, 160, 240, 1.2F, 1);
	ShakeCamera(ShakeStrength::Light, 4);
}

/** @brief The portal tearing open: a flash, cracks and shockwaves over the floor, and a storm of sparks. */
void PortalTear(const PortalFx &portal)
{
	const Colours c = PortalColours(portal);
	const Vec centre = portal.pos - Vec { 0, PortalLift };
	AddRing(centre, 0, 95, 200, 0, c.core, 0.85F, true, false);
	AddRing(centre, 20, 160, 420, 0, c.mid, 0.35F, true, false);
	AddRing(portal.pos, 0, TileRadius * 5, 650, 7, c.mid, 1, false, true, false, 0.02F);
	AddRing(portal.pos, 0, TileRadius * 3.4F, 900, 20, c.edge, 0.5F, false, true);
	AddRing(portal.pos, TileRadius * 0.6F, TileRadius * 2.8F, 500, 0, c.edge, 0.45F, true, true);
	AddCracks(portal.pos, TileRadius * 1.5F, 7, c.mid, 2200);
	Spray(centre, Scaled(110), 150, 520, 400, 1000, Shape::Streak, c.core, c.mid, 2.6F, 0.6F, -160, 220, 240, 1.1F, 1);
	Spray(portal.pos, Scaled(60), 120, 360, 450, 950, Shape::Streak, c.core, c.edge, 2, 0.4F, 40, 180, 280, 1.3F, 1);
	// Slow embers rising round it after the blast.
	Spray(portal.pos, Scaled(40), 10, 50, 1200, 2200, Shape::Dot, c.core, c.edge, 2.2F, 0.4F, 30, 90, -10, 0.5F, 0.9F);
	ShakeCamera(ShakeStrength::Medium, 7);
}

/** @brief A hero stepping out of the portal: the light they arrive in. */
void PortalArrival(const PortalFx &portal)
{
	const Colours c = PortalColours(portal);
	const Vec centre = portal.pos - Vec { 0, MetricsOf(portal).lift };
	AddRing(centre, 20, 130, 320, 0, c.core, 0.8F, true, false);
	AddRing(portal.pos, 0, TileRadius * 4, 600, 6, c.mid, 0.9F, false, true, false, 0.02F);
	AddRing(portal.pos, 0, TileRadius * 2.6F, 800, 16, c.edge, 0.4F, false, true);
	Spray(centre, Scaled(70), 90, 360, 450, 1000, Shape::Dot, c.core, c.mid, 2.6F, 0.4F, -100, 160, 200, 1.1F, 1);
	Spray(portal.pos, Scaled(40), 100, 300, 400, 800, Shape::Streak, c.core, c.edge, 1.8F, 0.4F, 30, 140, 260, 1.3F, 1);
	ShakeCamera(ShakeStrength::Light, 4);
}

/** @brief The portal folding shut: its last light snaps into a line and goes out in a few sparks. */
void PortalCollapse(const PortalFx &portal)
{
	const Colours c = PortalColours(portal);
	const Vec centre = portal.pos - Vec { 0, PortalLift };
	AddRing(centre, 60, 0, 260, 0, c.core, 0.6F, true, false);
	AddRing(portal.pos, TileRadius * 2.4F, 0, 360, 5, c.mid, 0.8F, false, true);
	Spray(centre, Scaled(30), 80, 260, 300, 700, Shape::Streak, c.core, c.edge, 1.8F, 0.3F, -80, 120, 220, 1.3F, 1);
}

/** @brief The portal's heartbeat: a ripple of light running out over the floor and a flare over its rim. */
void PortalBeat(const PortalFx &portal)
{
	const Colours c = PortalColours(portal);
	const Vec centre = portal.pos - Vec { 0, PortalLift };
	// The ripple over the floor dims the further it runs from the portal (Curtis 2026-10-21).
	AddRing(portal.pos, TileRadius * 0.6F, TileRadius * 3, 1100, 4, c.mid, 0.5F + 0.3F * portal.pull, false, true, false, 0.015F);
	Rings.back().fadeOut = true;
	AddRing(centre, PortalRx * 0.8F, PortalRx * 2.2F, 500, 0, c.mid, 0.3F, true, false);
}

/** @brief The embers a standing portal breathes: motes drawn in over its rim, sparks spilling from its foot, lightning on its rim. */
void PortalBreathe(PortalFx &portal, float ms)
{
	const Colours c = PortalColours(portal);
	const Vec centre = portal.pos - Vec { 0, PortalLift };
	const float pull = portal.pull;
	// Motes from the dark around it, drawn in over the rim and swallowed at the centre.
	for (int n = Occurrences((24 + 60 * pull) * Intensity(), ms); n > 0; n--) {
		const float a = Random(0, 2 * Pi);
		const float reach = Random(1.4F, 2.6F);
		Particle p;
		p.life = Random(500, 850);
		p.pos = portal.pos + Vec { std::cos(a) * PortalRx * reach, 0 };
		p.z = PortalLift - std::sin(a) * PortalRy * reach;
		p.vel = { -(p.pos.x - portal.pos.x) / p.life * 1000, 0 };
		p.vz = -(p.z - PortalLift) / p.life * 1000;
		p.size0 = 1.2F;
		p.size1 = 3;
		p.c0 = c.edge;
		p.c1 = c.core;
		p.alpha = 0.9F;
		p.shape = Shape::Streak;
		AddParticle(p);
	}
	// Sparks spilling out of its foot and drifting up, like the classic portal's, and embers blown out over the seal.
	for (int n = Occurrences(16 * Intensity(), ms); n > 0; n--) {
		Particle p;
		p.pos = portal.pos + Vec { Random(-PortalRx, PortalRx), Random(-8, 8) };
		p.vel = { Random(-14, 14), Random(-6, 6) };
		p.vz = Random(30, 90);
		p.drag = 0.5F;
		p.life = Random(800, 1600);
		p.size0 = 2;
		p.size1 = 0.3F;
		p.c0 = c.core;
		p.c1 = c.mid;
		AddParticle(p);
	}
	for (int n = Occurrences(6 * Intensity(), ms); n > 0; n--) {
		const float a = Random(0, 2 * Pi);
		Particle p;
		p.pos = portal.pos + Vec { std::cos(a) * PortalSealRadius, std::sin(a) * PortalSealRadius * 0.5F };
		p.vz = Random(20, 50);
		p.life = Random(900, 1500);
		p.size0 = 1.6F;
		p.size1 = 0.3F;
		p.c0 = c.mid;
		p.c1 = c.edge;
		AddParticle(p);
	}
	// Lightning crawls along the rim, and now and then a bolt crosses the mouth of it.
	for (int n = Occurrences(2.5F + 6 * pull, ms); n > 0; n--) {
		const float a = Random(0, 2 * Pi);
		const bool across = NextRandom() % 6 == 0;
		const float b = a + (across ? Random(2.2F, 4.1F) : Random(0.5F, 1.3F));
		const float k = across ? 0.85F : 1.02F;
		AddBolt(centre + Vec { std::cos(a) * PortalRx * k, std::sin(a) * PortalRy * k }, centre + Vec { std::cos(b) * PortalRx * k, std::sin(b) * PortalRy * k }, across ? 120 : 90, across ? 1.6F : 1.2F, c);
	}
	// A hero stepping in: the floor at their feet streams up into it.
	if (pull > 0.05F) {
		for (int n = Occurrences(90 * pull * Intensity(), ms); n > 0; n--) {
			Particle p;
			p.life = Random(300, 520);
			p.pos = portal.pos + Vec { Random(-TileRadius * 1.4F, TileRadius * 1.4F), Random(-TileRadius * 0.7F, TileRadius * 0.7F) };
			p.vel = { -(p.pos.x - portal.pos.x) / p.life * 1000, -(p.pos.y - portal.pos.y) / p.life * 1000 };
			p.vz = PortalLift / p.life * 1000;
			p.size0 = 1.6F;
			p.size1 = 2.8F;
			p.c0 = c.mid;
			p.c1 = c.core;
			p.shape = Shape::Streak;
			AddParticle(p);
		}
	}
	portal.beat -= ms * (1 + pull);
	if (portal.beat <= 0) {
		portal.beat = PortalBeatMs;
		PortalBeat(portal);
	}
}

/** @brief The red portal's summons: no light from above, but the floor splitting and hellfire welling up out of it. */
void RedPortalSummons(const PortalFx &portal)
{
	const Colours c = PortalColours(portal);
	AddRing(portal.pos, 0, RedPortalSealRadius * 1.4F, 650, 5, c.mid, 0.8F, false, true, false, 0.05F);
	AddRing(portal.pos, 0, RedPortalSealRadius * 0.9F, 1000, 0, c.edge, 0.5F, true, true);
	AddCracks(portal.pos, RedPortalSealRadius * 0.8F, 5, HellEmber, 1800);
	Spray(portal.pos, Scaled(40), 30, 140, 700, 1300, Shape::Dot, HellFlame, c.mid, 2.2F, 0.4F, 80, 220, 60, 0.8F, 1);
	Spray(portal.pos, Scaled(14), 10, 50, 1400, 2400, Shape::Puff, { 30, 12, 10 }, { 8, 4, 4 }, 10, 34, 20, 60, -5, 0.6F, 0.55F);
	ShakeCamera(ShakeStrength::Medium, 6);
}

/** @brief The red portal tearing open: a blast of hellfire, the floor cracking and scorching round it, black smoke and embers. */
void RedPortalTear(const PortalFx &portal)
{
	const Colours c = PortalColours(portal);
	const Vec centre = portal.pos - Vec { 0, RedPortalLift };
	AddRing(centre, 0, 125, 260, 0, HellEmber, 0.8F, true, false);
	AddRing(centre, 20, 200, 560, 0, c.mid, 0.4F, true, false);
	AddRing(portal.pos, 0, TileRadius * 6, 800, 9, c.mid, 1, false, true, false, 0.04F);
	AddRing(portal.pos, 0, TileRadius * 4, 1100, 24, c.edge, 0.6F, false, true);
	AddRing(portal.pos, TileRadius * 2.4F, TileRadius * 2.4F, 6000, 0, { 0, 0, 0 }, 0.45F, true, true, true, 0.3F);
	AddCracks(portal.pos, TileRadius * 2.4F, 9, HellEmber, 2600);
	Spray(centre, Scaled(130), 140, 480, 500, 1200, Shape::Streak, HellFlame, c.mid, 2.8F, 0.6F, -120, 260, 260, 1.1F, 1);
	Spray(portal.pos, Scaled(70), 100, 340, 500, 1100, Shape::Streak, c.core, c.edge, 2.2F, 0.4F, 60, 220, 300, 1.3F, 1);
	Spray(portal.pos, Scaled(24), 20, 90, 1600, 2800, Shape::Puff, { 34, 14, 10 }, { 6, 3, 3 }, 14, 46, 30, 80, -8, 0.6F, 0.6F);
	Spray(portal.pos, Scaled(50), 10, 60, 1600, 2800, Shape::Dot, c.core, c.mid, 2.2F, 0.3F, 40, 120, -10, 0.5F, 0.9F);
	ShakeCamera(ShakeStrength::Heavy, 9);
}

/** @brief The red portal guttering out: its fire sucked in, a last gout of smoke and a few falling embers. */
void RedPortalCollapse(const PortalFx &portal)
{
	const Colours c = PortalColours(portal);
	const Vec centre = portal.pos - Vec { 0, RedPortalLift };
	AddRing(centre, 90, 0, 340, 0, HellFlame, 0.6F, true, false);
	AddRing(portal.pos, RedPortalSealRadius * 1.3F, 0, 520, 6, c.mid, 0.8F, false, true);
	Spray(centre, Scaled(40), 80, 280, 400, 900, Shape::Streak, c.core, c.edge, 2, 0.3F, -80, 140, 240, 1.3F, 1);
	Spray(portal.pos, Scaled(16), 15, 60, 1500, 2600, Shape::Puff, { 30, 12, 10 }, { 6, 3, 3 }, 14, 44, 30, 70, -6, 0.6F, 0.55F);
}

/** @brief The red portal's heavy beat, with every other throb: a crimson ripple over the floor and a gust of embers. */
void RedPortalBeat(const PortalFx &portal)
{
	const Colours c = PortalColours(portal);
	const Vec centre = portal.pos - Vec { 0, RedPortalLift };
	AddRing(portal.pos, RedPortalSealRadius * 0.5F, RedPortalSealRadius * 1.9F, 1500, 6, c.mid, 0.55F + 0.3F * portal.pull, false, true, false, 0.03F);
	Rings.back().fadeOut = true;
	AddRing(centre, RedPortalRx * 0.8F, RedPortalRx * 2.4F, 650, 0, c.mid, 0.3F, true, false);
	Spray(portal.pos, Scaled(12), 10, 50, 1200, 2200, Shape::Dot, c.core, c.mid, 2, 0.3F, 50, 130, -10, 0.5F, 0.8F);
}

/** @brief A particle rising off the red portal: from the seal on the floor, or from a point on its rim. */
Particle RisingFromRedPortal(const PortalFx &portal, bool rim)
{
	Particle p;
	const float a = Random(0, 2 * Pi);
	if (rim) {
		p.pos = portal.pos + Vec { std::cos(a) * RedPortalRx, Random(-4, 4) };
		p.z = RedPortalLift - std::sin(a) * RedPortalRy;
	} else {
		const float r = Random(0.55F, 1.2F) * RedPortalSealRadius;
		p.pos = portal.pos + Vec { std::cos(a) * r, std::sin(a) * r * 0.5F };
	}
	return p;
}

/** @brief What the standing red portal gives off: embers and ash rising, black smoke rolling off it, sparks spat out, and now and then a tongue of flame. */
void RedPortalBreathe(PortalFx &portal, float ms)
{
	const Colours c = PortalColours(portal);
	const Vec centre = portal.pos - Vec { 0, RedPortalLift };
	const float pull = portal.pull;
	// Embers rising off the seal and the rim, drifting as they go.
	for (int n = Occurrences((26 + 30 * pull) * Intensity(), ms); n > 0; n--) {
		Particle p = RisingFromRedPortal(portal, NextRandom() % 3 == 0);
		p.vel = { Random(-18, 18), Random(-5, 5) };
		p.vz = Random(35, 110);
		p.drag = 0.35F;
		p.life = Random(1300, 2600);
		p.size0 = Random(1.4F, 2.4F);
		p.size1 = 0.2F;
		p.c0 = c.core;
		p.c1 = c.mid;
		AddParticle(p);
	}
	// Ash: dark flakes drifting up, slower.
	for (int n = Occurrences(10 * Intensity(), ms); n > 0; n--) {
		Particle p = RisingFromRedPortal(portal, false);
		p.vel = { Random(-12, 12), Random(-4, 4) };
		p.vz = Random(20, 55);
		p.drag = 0.2F;
		p.life = Random(2200, 3600);
		p.size0 = 1.4F;
		p.size1 = 0.8F;
		p.c0 = { 52, 44, 40 };
		p.c1 = { 22, 20, 20 };
		p.alpha = 0.75F;
		p.shape = Shape::Chunk;
		AddParticle(p);
	}
	// Black smoke rolling off the top of it.
	for (int n = Occurrences(5 * Intensity(), ms); n > 0; n--) {
		Particle p;
		p.pos = portal.pos + Vec { Random(-RedPortalRx * 0.8F, RedPortalRx * 0.8F), Random(-4, 4) };
		p.z = RedPortalLift + RedPortalRy * Random(0.5F, 0.95F);
		p.vel = { Random(-10, 10), 0 };
		p.vz = Random(18, 40);
		p.life = Random(2400, 3800);
		p.size0 = 12;
		p.size1 = 38;
		p.c0 = { 26, 10, 8 };
		p.c1 = { 6, 3, 3 };
		p.alpha = 0.45F;
		p.shape = Shape::Puff;
		AddParticle(p);
	}
	// Sparks spat out of its mouth, arcing down.
	for (int n = Occurrences(3 + 20 * pull, ms); n > 0; n--) {
		const float a = Random(0, 2 * Pi);
		const float speed = Random(60, 160);
		Particle p;
		p.pos = portal.pos + Vec { std::cos(a) * RedPortalRx * 0.5F, Random(-3, 3) };
		p.z = RedPortalLift - std::sin(a) * RedPortalRy * 0.5F;
		p.vel = { std::cos(a) * speed, Random(-10, 10) };
		p.vz = -std::sin(a) * speed + 60;
		p.gravity = 220;
		p.life = Random(400, 800);
		p.size0 = 1.6F;
		p.size1 = 0.4F;
		p.c0 = HellFlame;
		p.c1 = c.mid;
		p.shape = Shape::Streak;
		AddParticle(p);
	}
	// A hero stepping in: the floor at their feet streams up into it.
	if (pull > 0.05F) {
		for (int n = Occurrences(90 * pull * Intensity(), ms); n > 0; n--) {
			Particle p;
			p.life = Random(300, 520);
			p.pos = portal.pos + Vec { Random(-TileRadius * 1.4F, TileRadius * 1.4F), Random(-TileRadius * 0.7F, TileRadius * 0.7F) };
			p.vel = { -(p.pos.x - portal.pos.x) / p.life * 1000, -(p.pos.y - portal.pos.y) / p.life * 1000 };
			p.vz = RedPortalLift / p.life * 1000;
			p.size0 = 1.6F;
			p.size1 = 2.8F;
			p.c0 = c.mid;
			p.c1 = c.core;
			p.shape = Shape::Streak;
			AddParticle(p);
		}
	}
	// Now and then a tongue of flame licks up off the top of the rim, throwing sparks.
	if (portal.lick >= 0) {
		portal.lick += ms;
		if (portal.lick >= RedPortalLickMs)
			portal.lick = -1;
	}
	portal.nextLick -= ms * (1 + pull);
	if (portal.nextLick <= 0) {
		portal.nextLick = Random(1100, 3200);
		portal.lick = 0;
		portal.lickAngle = Random(Pi * 1.1F, Pi * 1.9F);
		const Vec at = centre + Vec { std::cos(portal.lickAngle) * RedPortalRx, std::sin(portal.lickAngle) * RedPortalRy };
		for (int n = Scaled(16); n > 0; n--) {
			Particle p;
			p.pos = { at.x + Random(-6, 6), portal.pos.y + Random(-3, 3) };
			p.z = portal.pos.y - at.y;
			p.vel = { std::cos(portal.lickAngle) * Random(20, 90), 0 };
			p.vz = Random(120, 280);
			p.gravity = 140;
			p.life = Random(500, 1000);
			p.size0 = 1.8F;
			p.size1 = 0.3F;
			p.c0 = HellFlame;
			p.c1 = HellEmber;
			p.shape = Shape::Streak;
			AddParticle(p);
		}
	}
	portal.beat -= ms * (1 + pull);
	if (portal.beat <= 0) {
		portal.beat = RedPortalPulseMs * 2;
		RedPortalBeat(portal);
	}
}

/** @brief While the red portal's seal burns in: sparks jumping off it and smoke curling up. */
void RedPortalKindles(const PortalFx &portal, float ms)
{
	const Colours c = PortalColours(portal);
	for (int n = Occurrences(70 * Intensity(), ms); n > 0; n--) {
		const float a = Random(0, 2 * Pi);
		const float r = Random(0.3F, 1.15F) * RedPortalSealRadius;
		Particle p;
		p.pos = portal.pos + Vec { std::cos(a) * r, std::sin(a) * r * 0.5F };
		p.vel = { Random(-30, 30), Random(-12, 12) };
		p.vz = Random(60, 170);
		p.gravity = 120;
		p.drag = 0.4F;
		p.life = Random(500, 1100);
		p.size0 = 1.8F;
		p.size1 = 0.3F;
		p.c0 = HellFlame;
		p.c1 = c.mid;
		AddParticle(p);
	}
	for (int n = Occurrences(9 * Intensity(), ms); n > 0; n--) {
		Particle p = RisingFromRedPortal(portal, false);
		p.vz = Random(20, 45);
		p.life = Random(1600, 2600);
		p.size0 = 8;
		p.size1 = 26;
		p.c0 = { 30, 12, 10 };
		p.c1 = { 8, 4, 4 };
		p.alpha = 0.4F;
		p.shape = Shape::Puff;
		AddParticle(p);
	}
}

void AdvancePortals(float ms)
{
	for (auto &[missile, portal] : Portals) {
		const PortalMetrics m = MetricsOf(portal);
		const float before = portal.age;
		if (before == 0 && !portal.torn) {
			if (portal.red)
				RedPortalSummons(portal);
			else
				PortalSummons(portal);
		}
		portal.age += ms;
		portal.pull += std::clamp(portal.pullTarget - portal.pull, -ms / 180, ms / 180);
		if (!portal.torn && before < m.tearStart && portal.age >= m.tearStart) {
			portal.torn = true;
			if (portal.red)
				RedPortalTear(portal);
			else
				PortalTear(portal);
		}
		if (portal.arrived == 0)
			PortalArrival(portal);
		if (portal.arrived >= 0)
			portal.arrived += ms;
		if (portal.red) {
			if (portal.age < m.tearStart)
				RedPortalKindles(portal, ms);
			else if (portal.age >= m.openMs)
				RedPortalBreathe(portal, ms);
			continue;
		}
		// Motes converging on the seal while it is written.
		if (portal.age < PortalTearStart) {
			const Colours c = PortalColours(portal);
			for (int n = Occurrences(110 * Intensity(), ms); n > 0; n--) {
				Particle p;
				p.life = Random(260, 450);
				const float a = Random(0, 2 * Pi);
				const float r = Random(PortalSealRadius * 1.1F, PortalSealRadius * 2.2F);
				p.pos = portal.pos + Vec { std::cos(a) * r, std::sin(a) * r * 0.5F };
				p.vel = (portal.pos - p.pos) * (1000 / p.life);
				p.size0 = 1.4F;
				p.size1 = 2.4F;
				p.c0 = c.edge;
				p.c1 = c.core;
				p.shape = Shape::Streak;
				AddParticle(p);
			}
		} else if (portal.age >= PortalOpenMs) {
			PortalBreathe(portal, ms);
		}
	}
	for (PortalFx &portal : ClosingPortals) {
		if (portal.closing == 0) {
			if (portal.red)
				RedPortalCollapse(portal);
			else
				PortalCollapse(portal);
		}
		portal.closing += ms;
	}
	std::erase_if(ClosingPortals, [](const PortalFx &portal) { return portal.closing >= MetricsOf(portal).closeMs; });
}

uint64_t HellCrackKey()
{
	if (leveltype != DTYPE_TOWN || atmosphere::Strength(atmosphere::Knob::HellCrack) <= 0)
		return 0;
	FindHellCrack();
	return HellCrack.found ? HellCrack.key : 0;
}

int HellCrackLights(CrackLight *out, int maxCount)
{
	if (HellCrackKey() == 0 || maxCount <= 0)
		return 0;
	const HellCrackState &crack = HellCrack;
	// One light every hundred pixels or so of crack, spread evenly along it.
	const int count = std::clamp(static_cast<int>(std::lround(2 * crack.half / 100.F)) + 1, 1, std::min(maxCount, 4));
	for (int i = 0; i < count; i++) {
		const float along = count == 1 ? 0.F : crack.half * 0.7F * (2.F * static_cast<float>(i) / static_cast<float>(count - 1) - 1);
		const Vec at = crack.middle + crack.way * along;
		float x;
		float y;
		WorldToFloor(at, x, y);
		out[i] = { x, y, along, 1.F / std::sqrt(static_cast<float>(count)) };
	}
	return count;
}

float HellCrackGlow(float along)
{
	if (!HellCrack.found)
		return 1;
	return CrackGlow(along, HellCrack.surge) / 0.95F;
}

void Advance(float ms)
{
	if (ms <= 0)
		return;
	AmbientTime += ms;
	weather::Advance(ms);
	if (weather::Enabled()) {
		AdvanceWeather(ms);
		AdvanceLens(ms);
	} else if (!Drops.empty() || !Splashes.empty() || LensWet()) {
		Drops.clear();
		Splashes.clear();
		LensClear();
	}
	EmitAmbient(ms);
	EmitHellCrack(ms);
	for (auto &[missile, trail] : Trails) {
		if (trail.count > 0) {
			const SkillLookScope skillLook(trail.skillKind, trail.skillId);
			EmitTrail(trail, trail.points[0], ms);
		}
	}
	AdvanceParticles(ms);
	AdvanceDebris(ms);
	AdvanceAir(ms);
	Age(Rings, ms);
	Age(Sigils, ms);
	Age(Rituals, ms);
	Age(Beams, ms);
	AdvancePortals(ms);
	Age(Cracks, ms);
	Age(Sweeps, ms);
	AdvanceIceSpikes(ms);
	AdvanceMiasmas(ms);
	AdvanceLobs(ms);
	Age(ThornBursts, ms);
	for (Bolt &bolt : Bolts) {
		bolt.reseedTimer += ms;
		if (bolt.reseedTimer >= 50) {
			bolt.reseedTimer = 0;
			bolt.seed = NextRandom() | 1;
		}
	}
	Age(Bolts, ms);
}

size_t ParticleCount()
{
	return Particles.size();
}

float FarthestParticleFrom(const Missile &missile)
{
	const Vec head = HeadOf(missile);
	float farthest = 0;
	for (const Particle &p : Particles)
		farthest = std::max(farthest, Length(p.pos - Vec { 0, p.z } - head));
	return farthest;
}

size_t ShapeCount()
{
	return Rings.size() + Sigils.size() + Rituals.size() + Bolts.size() + Cracks.size() + Sweeps.size() + IceSpikes.size() + Beams.size() + Miasmas.size() + Lobs.size() + ThornBursts.size();
}

size_t ThornsCueCount()
{
	return ThornBursts.size();
}

size_t AmbientCount()
{
	return Emitters.size();
}

size_t PortalCount()
{
	return Portals.size() + ClosingPortals.size();
}

size_t DropCount()
{
	return Drops.size();
}

void NoteUiPanels(const uint8_t *rgba, const uint8_t *hidden, int width, int height)
{
	if (rgba == nullptr || width <= 0 || height <= 0 || atmosphere::Value("lens_panels", 1.F) <= 0) {
		LensPanels.clear();
		LensPanelColumns = LensPanelRows = 0;
		return;
	}
	LensPanelColumns = (width + LensPanelCell - 1) / LensPanelCell;
	LensPanelRows = (height + LensPanelCell - 1) / LensPanelCell;
	LensPanels.assign(static_cast<size_t>(LensPanelColumns) * LensPanelRows, 0);
	// A square is solid when three of four points spread over it are: the panels, not the odd letter or line.
	const auto solid = [&](int x, int y) {
		x = std::min(x, width - 1);
		y = std::min(y, height - 1);
		const size_t at = static_cast<size_t>(y) * width + x;
		return rgba[at * 4 + 3] >= 240 || (hidden != nullptr && hidden[at] != 0);
	};
	for (int row = 0; row < LensPanelRows; row++) {
		const int y = row * LensPanelCell;
		for (int column = 0; column < LensPanelColumns; column++) {
			const int x = column * LensPanelCell;
			const int count = (solid(x + 1, y + 1) ? 1 : 0) + (solid(x + 3, y + 1) ? 1 : 0) + (solid(x + 1, y + 3) ? 1 : 0) + (solid(x + 3, y + 3) ? 1 : 0);
			LensPanels[static_cast<size_t>(row) * LensPanelColumns + column] = count >= 3 ? 1 : 0;
		}
	}
}

void LensPanelCounts(size_t &onPanels, size_t &strays)
{
	onPanels = 0;
	strays = 0;
	for (const LensWater &piece : LensWaters) {
		if (piece.panel)
			onPanels++;
		else if (LensSits(piece.kind) && LensOnPanel(piece.x, piece.y))
			strays++;
	}
	for (const LensRun &run : LensRuns)
		onPanels += run.live && run.panel ? 1 : 0;
	for (const LensLedge &ledge : LensLedges)
		onPanels += ledge.live ? 1 : 0;
	onPanels += LensTrail.size();
}

size_t LensDropCount()
{
	size_t count = LensWaters.size();
	for (const LensRun &run : LensRuns)
		count += run.live ? 1 : 0;
	return count;
}

namespace debris_test {

void Throw(DebrisKind kind, float x, float y, float z, float vx, float vy, float vz)
{
	ThrowDebris(kind, x, y, z, vx, vy, vz, 3, kind == DebrisKind::Spark ? 450 : DebrisMaxLife, { 82, 74, 64 });
}

size_t Count()
{
	return Debris.size();
}

Piece At(size_t index)
{
	const DebrisPiece &piece = Debris[index];
	return { piece.kind, piece.x, piece.y, piece.z, piece.vx, piece.vy, piece.vz, piece.bounces, piece.wallHits, piece.restAt >= 0, DebrisAlpha(piece), { piece.colour.r, piece.colour.g, piece.colour.b } };
}

} // namespace debris_test

#if !defined(USE_SDL1) && !defined(USE_SDL3)
#if SDL_VERSION_ATLEAST(2, 0, 18)
namespace {

struct Batch {
	std::vector<SDL_Vertex> vertices;
	std::vector<int> indices;

	void clear()
	{
		vertices.clear();
		indices.clear();
	}

	int add(Vec p, Rgb c, float alpha)
	{
		SDL_Vertex v;
		v.position = { p.x, p.y };
		v.color = { c.r, c.g, c.b, static_cast<uint8_t>(std::clamp(alpha, 0.F, 1.F) * 255) };
		v.tex_coord = { 0, 0 };
		vertices.push_back(v);
		return static_cast<int>(vertices.size()) - 1;
	}

	void tri(int a, int b, int c)
	{
		indices.push_back(a);
		indices.push_back(b);
		indices.push_back(c);
	}
};

Batch Glowing;
Batch Dark;
/** @brief Glowing and dark shapes lying on the floor, which hide behind whatever stands or lies on it. */
Batch Ground;
Batch GroundDark;
/** @brief Dark shapes standing on the floor (the portal's eye), blended on after the floor glow so they hide what lies under them. */
Batch Standing;
/** @brief The standing portals' own dark and glowing shapes, drawn before the rest so a hero in front can go over them. */
Batch PortalStanding;
Batch PortalGlowing;
/** @brief Idea 66: glow in the air and shafts of light, soft as they are: added straight onto the world, with no bloom. */
Batch Haze;

Vec ToScreen(Vec world)
{
	return (world - CameraOrigin) * CameraScale;
}

/** @brief A line with soft edges, fading to nothing at its sides. */
void SoftLine(Batch &batch, Vec a, Vec b, float width, Rgb ca, Rgb cb, float alphaA, float alphaB)
{
	a = ToScreen(a);
	b = ToScreen(b);
	width *= CameraScale;
	const Vec d = b - a;
	const float length = Length(d);
	if (length < 0.01F)
		return;
	const Vec n = Vec { -d.y / length, d.x / length } * (width / 2);
	const int a0 = batch.add(a + n, ca, 0);
	const int a1 = batch.add(a, ca, alphaA);
	const int a2 = batch.add(a - n, ca, 0);
	const int b0 = batch.add(b + n, cb, 0);
	const int b1 = batch.add(b, cb, alphaB);
	const int b2 = batch.add(b - n, cb, 0);
	batch.tri(a0, a1, b0);
	batch.tri(a1, b1, b0);
	batch.tri(a1, a2, b1);
	batch.tri(a2, b2, b1);
}

/** @brief A soft disc, bright in the middle; flat on the ground when ground is set. */
void SoftDisc(Batch &batch, Vec centre, float radius, Rgb colour, float alpha, bool ground, float edgeAlpha = 0)
{
	const Vec c = ToScreen(centre);
	radius *= CameraScale;
	if (radius < 0.3F)
		return;
	const int segments = std::clamp(static_cast<int>(radius / 3), 10, 40);
	const int middle = batch.add(c, colour, alpha);
	const int first = static_cast<int>(batch.vertices.size());
	for (int i = 0; i < segments; i++) {
		const float angle = 2 * Pi * i / segments;
		batch.add(c + Vec { std::cos(angle) * radius, std::sin(angle) * radius * (ground ? 0.5F : 1.F) }, colour, edgeAlpha);
	}
	for (int i = 0; i < segments; i++)
		batch.tri(middle, first + i, first + (i + 1) % segments);
}

/** @brief A speck: one bright point fading to nothing a radius away. Cheap, for the hundreds of droplets rain throws up. */
void Fleck(Batch &batch, Vec centre, float radius, Rgb colour, float alpha)
{
	const Vec c = ToScreen(centre);
	radius *= CameraScale;
	const int middle = batch.add(c, colour, alpha);
	const int right = batch.add(c + Vec { radius, 0 }, colour, 0);
	const int down = batch.add(c + Vec { 0, radius }, colour, 0);
	const int left = batch.add(c - Vec { radius, 0 }, colour, 0);
	const int up = batch.add(c - Vec { 0, radius }, colour, 0);
	batch.tri(middle, right, down);
	batch.tri(middle, down, left);
	batch.tri(middle, left, up);
	batch.tri(middle, up, right);
}

/**
 * @brief A disc that falls off the way a blurred light does: brightest in the middle, most of it gone a third of the way
 * out. Up below 1 squashes its upper half to that share of its height (a glow kept off what is above it).
 */
void BlurredDisc(Batch &batch, Vec centre, float radius, Rgb colour, float alpha, float up = 1)
{
	const Vec c = ToScreen(centre);
	radius *= CameraScale;
	if (radius < 0.5F)
		return;
	constexpr int Segments = 20;
	constexpr std::array<float, 3> At { 0.3F, 0.62F, 1.F };
	constexpr std::array<float, 3> Share { 0.5F, 0.15F, 0.F };
	const int middle = batch.add(c, colour, alpha);
	const int first = static_cast<int>(batch.vertices.size());
	for (size_t ring = 0; ring < At.size(); ring++) {
		for (int i = 0; i < Segments; i++) {
			const float angle = 2 * Pi * i / Segments;
			const float sine = std::sin(angle);
			batch.add(c + Vec { std::cos(angle), sine < 0 ? sine * up : sine } * (radius * At[ring]), colour, alpha * Share[ring]);
		}
	}
	for (int i = 0; i < Segments; i++) {
		const int next = (i + 1) % Segments;
		batch.tri(middle, first + i, first + next);
		for (int ring = 1; ring < static_cast<int>(At.size()); ring++) {
			const int inner = first + (ring - 1) * Segments;
			const int outer = first + ring * Segments;
			batch.tri(inner + i, outer + i, inner + next);
			batch.tri(inner + next, outer + i, outer + next);
		}
	}
}

/** @brief A ring with soft edges, flat on the ground; jitter makes it jagged, dashes break it up. */
void SoftRing(Batch &batch, Vec centre, float radius, float width, Rgb colour, float alpha, float jitter, uint32_t seed, int dashes = 0, float rotation = 0)
{
	const Vec c = ToScreen(centre);
	radius *= CameraScale;
	width *= CameraScale;
	if (radius < 0.5F)
		return;
	const int segments = std::clamp(static_cast<int>(radius / 4), 16, 72);
	const int first = static_cast<int>(batch.vertices.size());
	for (int i = 0; i < segments; i++) {
		const float angle = rotation + 2 * Pi * i / segments;
		const float r = radius * (1 + (jitter > 0 ? (SeededRandom(seed) - 0.5F) * 2 * jitter : 0));
		const Vec dir { std::cos(angle), std::sin(angle) * 0.5F };
		batch.add(c + dir * (r + width / 2), colour, 0);
		batch.add(c + dir * r, colour, alpha);
		batch.add(c + dir * std::max(r - width / 2, 0.F), colour, 0);
	}
	for (int i = 0; i < segments; i++) {
		if (dashes > 0 && (i * dashes * 2 / segments) % 2 == 1)
			continue;
		const int a = first + i * 3;
		const int b = first + ((i + 1) % segments) * 3;
		batch.tri(a, a + 1, b);
		batch.tri(a + 1, b + 1, b);
		batch.tri(a + 1, a + 2, b + 1);
		batch.tri(a + 2, b + 2, b + 1);
	}
}

float EaseOut(float t)
{
	t = std::clamp(t, 0.F, 1.F);
	return 1 - (1 - t) * (1 - t) * (1 - t);
}

/** @brief Whether an object's flame has a hero or monster in front of it this frame, so it goes under them. */
bool FlameIsBehind(int16_t flame)
{
	return flame >= 0 && FrontFresh && FrontUsed && FlameBehind[flame];
}

void DrawRings()
{
	for (const Ring &ring : Rings) {
		const float t = ring.age / ring.life;
		const float grow = ring.easeOut ? EaseOut(t) : t;
		const float radius = ring.r0 + (ring.r1 - ring.r0) * grow;
		// Bright at once, then fading out over its life, or as it spreads.
		const float alpha = ring.fadeOut ? ring.alpha * (1 - grow) * (1 - grow) : ring.alpha * (1 - t * t);
		Batch &batch = ring.ground ? (ring.dark ? GroundDark : Ground) : (ring.dark ? Dark : Glowing);
		if (ring.disc) {
			if (ring.dark && ring.jitter > 0) {
				// Scorch marks: an uneven dark patch.
				uint32_t seed = ring.seed;
				for (int i = 0; i < 4; i++) {
					const float angle = SeededRandom(seed) * 2 * Pi;
					SoftDisc(batch, OnGround(ring.pos, radius * 0.35F * SeededRandom(seed), angle), radius * (0.5F + 0.4F * SeededRandom(seed)), ring.colour, alpha, true);
				}
			} else {
				SoftDisc(batch, ring.pos, radius, ring.colour, alpha, ring.ground);
			}
		} else {
			SoftRing(batch, ring.pos, radius, ring.width + (ring.dark ? radius * 0.25F : 0), ring.colour, alpha, ring.jitter, ring.seed);
			if (!ring.dark)
				SoftRing(batch, ring.pos, radius, ring.width * 4, ring.colour, alpha * 0.25F, ring.jitter, ring.seed);
		}
	}
	for (const Ring &glow : FrameGlows) {
		if (glow.haze)
			BlurredDisc(Haze, glow.pos, glow.r1, glow.colour, glow.alpha);
		else if (!FlameIsBehind(glow.flame))
			SoftDisc(glow.ground ? Ground : Glowing, glow.pos, glow.r1, glow.colour, glow.alpha, glow.ground);
	}
}

/**
 * @brief A strand of electricity through the points: a white core inside a blue body inside a violet haze. Its
 * brightness runs from @p head at its first point through @p middle half way to @p tail at its last.
 */
void Filament(const std::vector<Vec> &points, float width, const Colours &c, float head, float middle, float tail)
{
	const float last = static_cast<float>(std::max<size_t>(points.size(), 2) - 1);
	const auto alphaAt = [&](size_t i) {
		const float u = static_cast<float>(i) / last;
		return u < 0.5F ? head + (middle - head) * u * 2 : middle + (tail - middle) * (u - 0.5F) * 2;
	};
	for (size_t i = 0; i + 1 < points.size(); i++) {
		const float a0 = alphaAt(i);
		const float a1 = alphaAt(i + 1);
		SoftLine(Glowing, points[i], points[i + 1], width * 5, c.edge, c.edge, a0 * 0.3F, a1 * 0.3F);
		SoftLine(Glowing, points[i], points[i + 1], width * 2.2F, c.mid, c.mid, a0 * 0.7F, a1 * 0.7F);
		SoftLine(Glowing, points[i], points[i + 1], width, c.core, c.core, a0, a1);
	}
}

/**
 * @brief Zig-zags a line of points: each joint between its ends is thrown sideways up to @p kick, mostly to the other
 * side from the joint before, so it kinks sharply like lightning rather than wriggling.
 */
std::vector<Vec> ZigZag(const std::vector<Vec> &line, float kick, uint32_t &seed)
{
	std::vector<Vec> points { line.front() };
	float side = SeededRandom(seed) < 0.5F ? 1.F : -1.F;
	for (size_t i = 1; i + 1 < line.size(); i++) {
		const Vec d = line[i + 1] - line[i - 1];
		const float length = std::max(Length(d), 0.01F);
		const Vec normal { -d.y / length, d.x / length };
		points.push_back(line[i] + normal * (side * (0.4F + 0.6F * SeededRandom(seed)) * kick));
		if (SeededRandom(seed) < 0.8F)
			side = -side;
	}
	points.push_back(line.back());
	return points;
}

/** @brief A jagged strand from one point to another in a few sharp kinks. */
std::vector<Vec> Jag(Vec from, Vec to, int steps, float kick, uint32_t &seed)
{
	std::vector<Vec> line;
	for (int i = 0; i <= steps; i++)
		line.push_back(from + (to - from) * (static_cast<float>(i) / steps));
	return ZigZag(line, kick, seed);
}

/**
 * @brief A charged bolt (Curtis 2026-10-22: its round head and tail looked like "little sperms floating around"): a short
 * bolt of jagged lightning along the path it has just flown, evenly bright with no ball at its head, a fainter second
 * strand twisting round it, forks flicking off it and now and then an arc down to the floor. It tears itself up and
 * re-forms every few hundredths of a second. Standing still, it crackles in place. Heavier and steadier than Arcing
 * Sparks' sparks (DrawArcingSpark), which fly the same missile.
 */
void DrawLightningBolt(const Comet &comet)
{
	const Colours &c = comet.colours;
	const float s = comet.scale;
	// A new shape every 45 ms (sooner for a faster look), different for each bolt; its brightness jumps with it.
	const float interval = std::max(45.F / comet.speed, 15.F);
	uint32_t seed = ((comet.seed * 2654435761U) ^ (static_cast<uint32_t>(AmbientTime / interval) * 40503U)) | 1;
	SeededRandom(seed);
	const float flash = (0.75F + 0.25F * SeededRandom(seed)) * comet.brightness;
	if (comet.still) {
		for (int i = 0; i < 3; i++) {
			const float angle = SeededRandom(seed) * 2 * Pi;
			const float reach = (8 + 10 * SeededRandom(seed)) * s;
			Filament(Jag(comet.head, comet.head + Vec { std::cos(angle), std::sin(angle) * 0.7F } * reach, 3, 3 * s, seed), 1.3F * s, c, flash, 0.7F * flash, 0.1F);
		}
		return;
	}

	// The path flown, newest first, carried straight on behind its oldest point so it always reaches the bolt's length.
	const float length = (comet.small ? 22.F : 36.F) * s;
	std::vector<Vec> path { comet.head };
	for (int i = 1; i < comet.pathCount; i++)
		path.push_back(comet.path[i]);
	const Vec oldest = path.back();
	Vec onward = path.size() >= 2 ? oldest - path[path.size() - 2] : comet.dir * -1;
	onward = onward * (1 / std::max(Length(onward), 0.01F));
	path.push_back(oldest + onward * length);

	// Joints evenly spaced back along it, then zig-zagged: a main strand and a fainter one twisting round it.
	constexpr int Joints = 6;
	std::vector<Vec> spine;
	size_t segment = 0;
	float segmentStart = 0;
	for (int n = 0; n < Joints; n++) {
		const float d = length * static_cast<float>(n) / (Joints - 1);
		while (segment + 2 < path.size() && segmentStart + Length(path[segment + 1] - path[segment]) < d) {
			segmentStart += Length(path[segment + 1] - path[segment]);
			segment++;
		}
		const Vec span = path[segment + 1] - path[segment];
		const float f = std::clamp((d - segmentStart) / std::max(Length(span), 0.01F), 0.F, 1.F);
		spine.push_back(path[segment] + span * f);
	}
	const std::vector<Vec> body = ZigZag(spine, 7 * s, seed);
	Filament(body, 2.4F * s, c, 0.8F * flash, flash, 0.25F * flash);
	Filament(ZigZag(spine, 5 * s, seed), 1.4F * s, c, 0.4F * flash, 0.5F * flash, 0);

	// Forks flicking off its joints, never the same two frames running.
	for (int f = 0; f < 3; f++) {
		if (SeededRandom(seed) < 0.4F)
			continue;
		const size_t at = 1 + static_cast<size_t>(SeededRandom(seed) * static_cast<float>(body.size() - 3));
		const Vec along = body[at + 1] - body[at];
		const float turn = (SeededRandom(seed) < 0.5F ? 1.F : -1.F) * (0.5F + 0.7F * SeededRandom(seed));
		const Vec way { along.x * std::cos(turn) - along.y * std::sin(turn), along.x * std::sin(turn) + along.y * std::cos(turn) };
		const Vec end = body[at] + way * ((8 + 9 * SeededRandom(seed)) * s / std::max(Length(way), 0.01F));
		Filament(Jag(body[at], end, 3, 3 * s, seed), 1.1F * s, c, 0.8F * flash, 0.5F * flash, 0);
	}
	// Now and then it arcs down to the floor beneath it.
	if (!comet.small && SeededRandom(seed) < 0.4F) {
		const Vec floor = comet.head + Vec { (SeededRandom(seed) - 0.5F) * 16 * s, comet.lift };
		Filament(Jag(comet.head, floor, 3, 3 * s, seed), 1.1F * s, c, 0.6F * flash, 0.5F * flash, 0.4F * flash);
		SoftDisc(Glowing, floor, 4 * s, c.mid, 0.4F * flash, true);
	}
}

/**
 * @brief An Arcing Sparks spark (Curtis 2026-10-23: it looked just like Charged Bolt): a small, quick violet spark, a hot
 * point with a few short spikes flicking off it and a short jittery tail, re-forming twice as often as a charged bolt.
 * DrawSparkArcs jumps lightning between sparks flying near each other.
 */
void DrawArcingSpark(const Comet &comet)
{
	const Colours &c = comet.colours;
	const float s = comet.scale * 0.75F;
	const float interval = std::max(20.F / comet.speed, 8.F);
	uint32_t seed = ((comet.seed * 2654435761U) ^ (static_cast<uint32_t>(AmbientTime / interval) * 40503U)) | 1;
	SeededRandom(seed);
	const float flash = (0.6F + 0.4F * SeededRandom(seed)) * comet.brightness;
	// The hot point it flies on, jittering about its path.
	const Vec point = comet.head + Vec { SeededRandom(seed) - 0.5F, SeededRandom(seed) - 0.5F } * (3 * s);
	SoftDisc(Glowing, point, 5 * s, c.mid, 0.45F * flash, false);
	SoftDisc(Glowing, point, 2 * s, c.core, flash, false);
	const int spikes = 2 + static_cast<int>(SeededRandom(seed) * 3);
	for (int i = 0; i < spikes; i++) {
		const float angle = SeededRandom(seed) * 2 * Pi;
		const float reach = (4 + 7 * SeededRandom(seed)) * s;
		Filament(Jag(point, point + Vec { std::cos(angle), std::sin(angle) * 0.7F } * reach, 2, 2 * s, seed), 0.8F * s, c, flash, 0.5F * flash, 0);
	}
	if (comet.still)
		return;
	const Vec back = comet.pathCount >= 2 ? comet.path[1] - comet.head : comet.dir * -1;
	const Vec way = back * (1 / std::max(Length(back), 0.01F));
	Filament(Jag(point, point + way * (14 * s), 3, 3.5F * s, seed), 0.9F * s, c, 0.8F * flash, 0.4F * flash, 0);
}

/** @brief Arcing Sparks' sparks arc to each other: now and then a thin strand of lightning jumps between two close by. */
void DrawSparkArcs()
{
	const auto window = static_cast<uint32_t>(AmbientTime / 30);
	for (size_t i = 0; i < FrameComets.size(); i++) {
		const Comet &a = FrameComets[i];
		if (!a.sparks)
			continue;
		for (size_t j = i + 1; j < FrameComets.size(); j++) {
			const Comet &b = FrameComets[j];
			if (!b.sparks)
				continue;
			const float distance = Length(b.head - a.head);
			if (distance < 6 || distance > 70 * a.scale)
				continue;
			uint32_t seed = ((a.seed ^ (b.seed * 2654435761U)) + (window * 40503U)) | 1;
			SeededRandom(seed);
			if (SeededRandom(seed) > 0.35F)
				continue;
			const float flash = (0.5F + 0.4F * SeededRandom(seed)) * a.brightness;
			const int steps = std::clamp(static_cast<int>(distance / 12), 2, 6);
			Filament(Jag(a.head, b.head, steps, 5 * a.scale, seed), 0.7F * a.scale, a.colours, flash, 0.8F * flash, flash);
			// One arc from each spark.
			break;
		}
	}
}

/**
 * @brief A bone projectile: a solid pale shaft with a sharp point and a knobbed butt, lit on one side, with only a faint
 * sheen of light round it; its dust trail comes from EmitTrail. A small bolt is a short shard, a big one a spear.
 */
void DrawBoneShard(const Comet &comet)
{
	const Colours &c = comet.colours;
	const float s = comet.scale;
	const Vec dir = comet.dir;
	const Vec side { -dir.y, dir.x };
	const float length = (comet.small ? 26.F : 58.F) * s;
	const float width = (comet.small ? 3.F : 5.F) * s;
	const Vec tip = comet.head + dir * (12 * s);
	const Vec neck = comet.head - dir * (length * 0.12F);
	const Vec butt = comet.head - dir * length;
	const float alpha = std::min(comet.brightness, 1.F);
	const Rgb lit = Mix(c.core, { 255, 255, 255 }, 0.2F);
	const Rgb shade = Mix(c.edge, { 60, 52, 40 }, 0.3F);
	const auto tri = [&](Vec a, Rgb ca, Vec b, Rgb cb, Vec d, Rgb cd) {
		Dark.tri(Dark.add(ToScreen(a), ca, alpha), Dark.add(ToScreen(b), cb, alpha), Dark.add(ToScreen(d), cd, alpha));
	};
	// The point, then the shaft narrowing a little to the butt; the lit half and the shadowed half.
	tri(tip, lit, neck + side * width, lit, neck, c.mid);
	tri(tip, c.mid, neck, c.mid, neck - side * width, shade);
	tri(neck, c.mid, neck + side * width, lit, butt + side * (width * 0.6F), c.mid);
	tri(neck, c.mid, butt + side * (width * 0.6F), c.mid, butt, c.mid);
	tri(neck, c.mid, butt, c.mid, butt - side * (width * 0.6F), shade);
	tri(neck, c.mid, butt - side * (width * 0.6F), shade, neck - side * width, shade);
	// The knob of the joint at its butt.
	if (!comet.small) {
		const float knob = width * 1.15F;
		tri(butt + side * knob, lit, butt - dir * (knob * 1.2F), c.mid, butt - side * knob, shade);
		tri(butt + side * knob, lit, butt + dir * (knob * 0.6F), c.mid, butt - side * knob, shade);
	}
	// A dull sheen along its lit edge and a faint pale light round it, so it reads in the dark without glowing like fire.
	SoftLine(Glowing, tip, butt + side * (width * 0.5F), 1.5F * s, lit, c.mid, 0.35F * alpha, 0.05F * alpha);
	SoftLine(Glowing, comet.head, butt, width * 3.5F, c.mid, c.edge, 0.12F * alpha, 0);
}

/** @brief Projectile bodies: a white-hot head and a tail tapering back along the flight, shaped by the element. */
void DrawComets()
{
	DrawSparkArcs();
	for (const Comet &comet : FrameComets) {
		if (comet.sparks) {
			DrawArcingSpark(comet);
			continue;
		}
		if (comet.bolt) {
			DrawLightningBolt(comet);
			continue;
		}
		const Colours &c = comet.colours;
		uint32_t seed = comet.seed + static_cast<uint32_t>(AmbientTime * 0.05F);
		const float s = comet.scale;
		const Vec back = comet.dir * -1;
		const Vec side { -comet.dir.y, comet.dir.x };
		switch (comet.element) {
		case Element::Cold: {
			// A long glassy shard: sharp nose, a pale core and a thin frosty tail.
			const Vec nose = comet.head + comet.dir * (10 * s);
			SoftLine(Glowing, nose, comet.head + back * (16 * s), 9 * s, c.core, c.mid, 1.F, 0.8F);
			SoftLine(Glowing, comet.head + back * (10 * s), comet.head + back * (46 * s), 6 * s, c.mid, c.edge, 0.7F, 0);
			SoftLine(Glowing, comet.head + side * (5 * s), comet.head - side * (5 * s), 5 * s, c.core, c.core, 0.5F, 0.5F);
			break;
		}
		case Element::Lightning: {
			// A crackling spark: a jagged tail that changes every frame.
			Vec at = comet.head;
			for (int i = 0; i < 4; i++) {
				const Vec next = at + back * (9 * s) + side * ((SeededRandom(seed) - 0.5F) * 10 * s);
				SoftLine(Glowing, at, next, 4 * s, c.core, c.mid, 1.F - i * 0.2F, 0.8F - i * 0.2F);
				at = next;
			}
			SoftDisc(Glowing, comet.head, 6 * s, c.core, 1, false);
			break;
		}
		case Element::Bone:
			DrawBoneShard(comet);
			break;
		case Element::Poison: {
			// A wobbling glob of venom: a dark green skin round a bright sickly heart, slopping a tail behind it.
			const float wobble = 1 + 0.12F * std::sin(AmbientTime * 0.03F + static_cast<float>(comet.seed % 97));
			SoftLine(Glowing, comet.head, comet.head + back * (26 * s) + side * ((SeededRandom(seed) - 0.5F) * 5 * s), 10 * s, c.mid, c.edge, 0.7F, 0);
			SoftDisc(Dark, comet.head, 8 * s * wobble, { 44, 70, 14 }, 0.85F, false, 0.6F);
			SoftDisc(Glowing, comet.head, 6 * s / wobble, c.mid, 0.9F, false);
			SoftDisc(Glowing, comet.head + side * (1.5F * s) - comet.dir * (1.5F * s), 3 * s, c.core, 1, false);
			SoftDisc(Glowing, comet.head, 16 * s, c.edge, 0.25F, false);
			break;
		}
		default: {
			// Fire and the rest: a flickering flame licking back from a white-hot head.
			const float flicker = 0.85F + 0.3F * SeededRandom(seed);
			const float length = (comet.small ? 18.F : 34.F) * s * flicker;
			SoftLine(Glowing, comet.head, comet.head + back * length + side * ((SeededRandom(seed) - 0.5F) * 6 * s), (comet.small ? 8.F : 14.F) * s, c.mid, c.edge, 0.9F, 0);
			SoftLine(Glowing, comet.head, comet.head + back * (length * 0.55F), (comet.small ? 4.F : 7.F) * s, c.core, c.mid, 1.F, 0.2F);
			SoftDisc(Glowing, comet.head, (comet.small ? 4.F : 7.F) * s, c.core, 1, false);
			break;
		}
		}
	}
}

/** @brief The particles, or with @p behind only those of the flames with a hero or monster in front of them. */
void DrawParticles(bool behind = false)
{
	// Behind, the smoke goes with the portals' own dark shapes, under the sprites drawn back over them.
	Batch &dark = behind ? Standing : Dark;
	for (const Particle &p : Particles) {
		if (FlameIsBehind(p.flame) != behind)
			continue;
		const float t = p.age / p.life;
		const float size = p.size0 + (p.size1 - p.size0) * t;
		const Rgb colour = Mix(p.c0, p.c1, t);
		const Vec at = p.pos - Vec { 0, p.z };
		switch (p.shape) {
		case Shape::Dot:
			SoftDisc(Glowing, at, size * 2.2F, colour, p.alpha * (1 - t) * 0.5F, false);
			SoftDisc(Glowing, at, size, colour, p.alpha * (1 - t * t), false);
			break;
		case Shape::Streak: {
			const Vec tail = at - (p.vel - Vec { 0, p.vz }) * 0.035F;
			SoftLine(Glowing, at, tail, size * 2, colour, p.c1, p.alpha * (1 - t), 0);
			break;
		}
		case Shape::Shard: {
			const Vec v = p.vel - Vec { 0, p.vz };
			const float speed = std::max(Length(v), 1.F);
			const Vec dir = v * (1 / speed);
			const Vec side { -dir.y * size * 0.35F, dir.x * size * 0.35F };
			const Vec tip = ToScreen(at + dir * size * 1.5F);
			const Vec back = at - dir * size;
			const int a = Glowing.add(tip, colour, p.alpha * (1 - t));
			const int b = Glowing.add(ToScreen(back + side), p.c1, p.alpha * (1 - t) * 0.6F);
			const int c = Glowing.add(ToScreen(back - side), p.c1, p.alpha * (1 - t) * 0.6F);
			Glowing.tri(a, b, c);
			break;
		}
		case Shape::Chunk: {
			const Vec c = ToScreen(at);
			const float h = size * CameraScale;
			const float alpha = p.alpha * std::min(1.F, (1 - t) * 3);
			const int a = dark.add(c + Vec { -h, -h }, colour, alpha);
			const int b = dark.add(c + Vec { h, -h * 0.6F }, colour, alpha);
			const int d = dark.add(c + Vec { h * 0.7F, h }, colour, alpha);
			const int e = dark.add(c + Vec { -h * 0.8F, h * 0.8F }, colour, alpha);
			dark.tri(a, b, d);
			dark.tri(a, d, e);
			break;
		}
		case Shape::Puff:
			SoftDisc(dark, at, size, colour, p.alpha * std::sin(Pi * t), false, 0);
			break;
		}
	}
}

/** @brief A small soft shadow on the floor under a piece in the air, fainter the higher it is. */
void DebrisShadow(Vec floor, float size, float z, float alpha)
{
	if (z < 1)
		return;
	const float a = alpha * 0.32F * std::clamp(1 - z / 90, 0.F, 1.F);
	if (a < 0.02F)
		return;
	const Vec c = ToScreen(floor);
	const float r = size * 1.3F * CameraScale;
	constexpr Rgb Shadow { 18, 14, 12 };
	const int middle = Dark.add(c, Shadow, a);
	constexpr int Segments = 6;
	for (int i = 0; i < Segments; i++) {
		const float angle = 2 * Pi * static_cast<float>(i) / Segments;
		Dark.add(c + Vec { std::cos(angle) * r, std::sin(angle) * r * 0.5F }, Shadow, 0);
	}
	for (int i = 0; i < Segments; i++)
		Dark.tri(middle, middle + 1 + i, middle + 1 + (i + 1) % Segments);
}

/** @brief The physics debris: stone chips and drops of blood blended dark, sparks glowing. */
void DrawDebris()
{
	for (const DebrisPiece &piece : Debris) {
		const float alpha = DebrisAlpha(piece);
		if (alpha <= 0.01F)
			continue;
		const Vec floor = FloorToWorld(piece.x, piece.y);
		const Vec at = floor - Vec { 0, piece.z };
		switch (piece.kind) {
		case DebrisKind::Rubble: {
			DebrisShadow(floor, piece.size, piece.z, alpha);
			// A tumbling chip: a few uneven corners round a lighter middle, lit from the upper left.
			const Vec c = ToScreen(at);
			const auto scaled = [&](float s) {
				return Rgb { static_cast<uint8_t>(std::min(piece.colour.r * s, 235.F)), static_cast<uint8_t>(std::min(piece.colour.g * s, 235.F)), static_cast<uint8_t>(std::min(piece.colour.b * s, 235.F)) };
			};
			const Rgb lit = scaled(1.25F);
			const Rgb shade = scaled(0.75F);
			const int middle = Dark.add(c, lit, alpha);
			uint32_t seed = piece.seed;
			const int corners = piece.corners;
			for (int i = 0; i < corners; i++) {
				const float angle = piece.angle + 2 * Pi * static_cast<float>(i) / static_cast<float>(corners);
				const float r = piece.size * CameraScale * (0.7F + 0.5F * SeededRandom(seed));
				const Vec dir { std::cos(angle), std::sin(angle) };
				const float light = std::clamp(0.5F - 0.5F * (dir.x * 0.6F + dir.y * 0.8F), 0.F, 1.F);
				Dark.add(c + dir * r, Mix(shade, piece.colour, light), alpha);
			}
			for (int i = 0; i < corners; i++)
				Dark.tri(middle, middle + 1 + i, middle + 1 + (i + 1) % corners);
			break;
		}
		case DebrisKind::Spark: {
			// A short bright streak along its flight, hot yellow-white cooling to orange; never pure white.
			const Vec flight { (piece.vx - piece.vy) * 32, (piece.vx + piece.vy) * 16 - piece.vz };
			const float speed = std::max(Length(flight), 1.F);
			const Vec tail = at - flight * (std::min(speed * 0.025F, 10.F) / speed);
			const float t = std::clamp(piece.age / piece.life, 0.F, 1.F);
			const Rgb head = Mix(piece.colour, { 255, 150, 60 }, t);
			SoftLine(Glowing, at, tail, piece.size * 2, head, { 230, 110, 40 }, alpha, 0);
			break;
		}
		case DebrisKind::Droplet: {
			const Rgb colour = piece.grounded ? Mix(piece.colour, { 62, 4, 6 }, 0.4F) : piece.colour;
			if (!piece.grounded) {
				DebrisShadow(floor, piece.size, piece.z, alpha);
				// A drop drawn out a little along its flight.
				const Vec flight { (piece.vx - piece.vy) * 32, (piece.vx + piece.vy) * 16 - piece.vz };
				const float speed = std::max(Length(flight), 1.F);
				const Vec dir = flight * (1 / speed);
				const Vec side { -dir.y * piece.size * 0.6F, dir.x * piece.size * 0.6F };
				const float stretch = piece.size * std::min(1.F + speed / 250, 2.2F);
				const int a = Dark.add(ToScreen(at + dir * stretch), colour, alpha);
				const int b = Dark.add(ToScreen(at + side), colour, alpha);
				const int c = Dark.add(ToScreen(at - dir * piece.size * 0.7F), colour, alpha);
				const int d = Dark.add(ToScreen(at - side), colour, alpha);
				Dark.tri(a, b, c);
				Dark.tri(a, c, d);
			} else {
				// Settled: a small flat splat on the floor.
				const Vec c = ToScreen(floor);
				const float r = piece.size * 1.4F * CameraScale;
				const int middle = Dark.add(c, colour, alpha * 0.9F);
				constexpr int Segments = 6;
				for (int i = 0; i < Segments; i++) {
					const float angle = piece.angle + 2 * Pi * static_cast<float>(i) / Segments;
					Dark.add(c + Vec { std::cos(angle) * r, std::sin(angle) * r * 0.5F }, colour, alpha * 0.5F);
				}
				for (int i = 0; i < Segments; i++)
					Dark.tri(middle, middle + 1 + i, middle + 1 + (i + 1) % Segments);
			}
			break;
		}
		}
	}
}

void DrawBolts()
{
	for (const Bolt &bolt : Bolts) {
		const float t = bolt.age / bolt.life;
		const float alpha = 1 - t * t;
		// Midpoint displacement: each pass halves every segment and kicks its middle sideways.
		std::vector<Vec> points { bolt.from, bolt.to };
		uint32_t seed = bolt.seed;
		float kick = Length(bolt.to - bolt.from) * 0.25F;
		for (int generation = 0; generation < 5; generation++) {
			std::vector<Vec> next;
			next.reserve(points.size() * 2);
			for (size_t i = 0; i + 1 < points.size(); i++) {
				const Vec a = points[i];
				const Vec b = points[i + 1];
				const Vec d = b - a;
				const float length = std::max(Length(d), 0.01F);
				const Vec n { -d.y / length, d.x / length };
				next.push_back(a);
				next.push_back((a + b) * 0.5F + n * ((SeededRandom(seed) - 0.5F) * 2 * kick));
			}
			next.push_back(points.back());
			points = std::move(next);
			kick *= 0.5F;
		}
		for (size_t i = 0; i + 1 < points.size(); i++) {
			SoftLine(Glowing, points[i], points[i + 1], bolt.width * 5, bolt.colours.edge, bolt.colours.edge, alpha * 0.45F, alpha * 0.45F);
			SoftLine(Glowing, points[i], points[i + 1], bolt.width, bolt.colours.core, bolt.colours.core, alpha, alpha);
		}
		SoftDisc(Glowing, bolt.from, bolt.width * 6, bolt.colours.mid, alpha * 0.8F, false);
		SoftDisc(Glowing, bolt.to, bolt.width * 6, bolt.colours.mid, alpha * 0.8F, false);
	}
}

void DrawCracks()
{
	for (const Crack &crack : Cracks) {
		const float t = crack.age / crack.life;
		// The cracks tear open quickly, glow, cool, then fade away.
		const float open = EaseOut(crack.age / 180.F);
		const float fade = t < 0.75F ? 1.F : 1 - (t - 0.75F) / 0.25F;
		const float heat = std::max(0.F, 1 - crack.age / 1600.F);
		const size_t shown = static_cast<size_t>(crack.segments.size() * open);
		for (size_t i = 0; i < shown; i++) {
			const Vec a = crack.pos + crack.segments[i][0];
			const Vec b = crack.pos + crack.segments[i][1];
			SoftLine(GroundDark, a, b, 4, { 15, 10, 8 }, { 15, 10, 8 }, 0.85F * fade, 0.85F * fade);
			if (heat > 0) {
				SoftLine(Ground, a, b, 2, crack.glow, crack.glow, heat, heat);
				SoftLine(Ground, a, b, 8, crack.glow, crack.glow, heat * 0.3F, heat * 0.3F);
			}
		}
	}
}

float EaseOutBack(float t)
{
	t = std::clamp(t, 0.F, 1.F) - 1;
	constexpr float Overshoot = 2.2F;
	return 1 + (Overshoot + 1) * t * t * t + Overshoot * t * t;
}

/** @brief The big pieces of a shattered spike: faceted slabs of ice, darker on the left face, fading as they lie. */
void DrawIceChunks(const IceSpikeFx &fx)
{
	const Colours cold = ColoursOf(Element::Cold);
	for (const IceChunk &chunk : fx.chunks) {
		const float alpha = std::clamp((chunk.life - chunk.age) / 400, 0.F, 1.F);
		if (alpha <= 0)
			continue;
		const float c = std::cos(chunk.angle);
		const float s = std::sin(chunk.angle);
		const Vec centre = chunk.pos + Vec { 0, -chunk.z };
		// Local x to the right, y up the crystal; turned by its tumble.
		const auto at = [&](float x, float y) { return centre + Vec { x * c + y * s, x * s - y * c }; };
		const float h = chunk.height / 2;
		const Vec bl = at(-chunk.wb / 2, -h);
		const Vec bm = at(chunk.wb * 0.05F, -h - chunk.wb * 0.12F);
		const Vec br = at(chunk.wb / 2, -h);
		const Vec tl = at(-chunk.wt / 2, h);
		const Vec tm = at(chunk.wt * 0.05F, h + (chunk.wt > 0.5F ? -chunk.wt * 0.12F : 0));
		const Vec tr = at(chunk.wt / 2, h);
		const bool bone = fx.kind != SpikeKind::Ice;
		const SpikePalette pal = PaletteOf(fx.kind);
		const Rgb shadow = bone ? pal.shade : Rgb { 30, 75, 135 };
		const Rgb face = bone ? Mix(pal.shade, pal.face, 0.92F) : Rgb { 80, 150, 215 };
		const Rgb lit = bone ? pal.lit : Rgb { 175, 220, 250 };
		const auto quad = [&](Vec a, Vec b, Vec d, Vec e, Rgb ca, Rgb cb) {
			const int va = Dark.add(ToScreen(a), ca, 0.85F * alpha);
			const int vb = Dark.add(ToScreen(b), cb, 0.85F * alpha);
			const int vd = Dark.add(ToScreen(d), cb, 0.85F * alpha);
			const int ve = Dark.add(ToScreen(e), ca, 0.85F * alpha);
			Dark.tri(va, vb, vd);
			Dark.tri(va, vd, ve);
		};
		quad(bl, bm, tm, tl, shadow, face);
		quad(bm, br, tr, tm, face, lit);
		if (bone)
			continue;
		// Light along its edges, and a bright fresh break where it snapped off.
		SoftLine(Glowing, bm, tm, 1.4F, lit, lit, 0.3F * alpha, 0.45F * alpha);
		SoftLine(Glowing, br, tr, 1.6F, lit, { 255, 255, 255 }, 0.35F * alpha, 0.55F * alpha);
		if (chunk.wt > 0.5F)
			SoftLine(Glowing, tl, tr, 1.8F, { 235, 248, 255 }, { 235, 248, 255 }, 0.6F * alpha, 0.6F * alpha);
		SoftLine(Glowing, bl, br, 1.6F, cold.core, cold.core, 0.4F * alpha, 0.4F * alpha);
	}
}

/** @brief A spike of bone: a curved, tapering horn with a knuckle near its foot, ivory on its lit side and dun in the shade. */
void DrawBoneSpike(const IceSpikeFx &fx, const Crystal &crystal, float t)
{
	const float local = t - crystal.delay;
	if (local <= 0)
		return;
	// Bone grinds up a little slower than ice punches up, and overshoots less.
	const float rise = std::min(EaseOutBack(local / (IceSpikeRise * 1.6F)), 1.08F);
	const float h = crystal.height * rise;
	const Vec base = fx.pos + crystal.base;
	const Vec up = crystal.lean + Vec { 0, -1 };
	const float fresh = std::max(0.F, 1 - local / 260.F);
	constexpr int Steps = 6;
	std::array<Vec, Steps + 1> spine;
	std::array<float, Steps + 1> half;
	for (int k = 0; k <= Steps; k++) {
		const float f = static_cast<float>(k) / Steps;
		spine[k] = base + up * (h * f) + crystal.curl * (f * f * rise);
		half[k] = crystal.width * 0.5F * (1 - f) * (k == 1 ? 1.12F : 1.F);
	}
	const SpikePalette pal = PaletteOf(fx.kind);
	const bool thorn = fx.kind == SpikeKind::Thorn;
	const Rgb shade = pal.shade;
	const Rgb face = pal.face;
	const Rgb lit = Mix(pal.lit, thorn ? pal.lit : Rgb { 255, 252, 244 }, fresh);
	// Earth heaped at its foot.
	SoftDisc(GroundDark, base, crystal.width * 0.9F, { 46, 37, 28 }, 0.5F, true);
	std::array<Vec, Steps + 1> left;
	std::array<Vec, Steps + 1> right;
	for (int k = 0; k <= Steps; k++) {
		Vec along = spine[std::min(k + 1, Steps)] - spine[std::max(k - 1, 0)];
		const float length = std::max(Length(along), 0.01F);
		along = along * (1 / length);
		const Vec side { -along.y, along.x };
		left[k] = spine[k] - side * half[k];
		right[k] = spine[k] + side * half[k];
	}
	const auto vertex = [](Vec p, Rgb colour) { return Dark.add(ToScreen(p), colour, 0.95F); };
	for (int k = 0; k < Steps; k++) {
		// The foot is darker with earth, the point pale.
		const float f = static_cast<float>(k) / Steps;
		const Rgb dirt = Mix(pal.dirt, shade, std::min(1.F, f * 3));
		const int sl0 = vertex(left[k], Mix(dirt, shade, 0.5F));
		const int sm0 = vertex(spine[k], Mix(dirt, face, std::min(1.F, f * 3)));
		const int sl1 = vertex(left[k + 1], shade);
		const int sm1 = vertex(spine[k + 1], face);
		Dark.tri(sl0, sm0, sm1);
		Dark.tri(sl0, sm1, sl1);
		const int rm0 = vertex(spine[k], Mix(dirt, face, std::min(1.F, f * 3)));
		const int rr0 = vertex(right[k], Mix(dirt, lit, std::min(1.F, f * 3)));
		const int rm1 = vertex(spine[k + 1], face);
		const int rr1 = vertex(right[k + 1], lit);
		Dark.tri(rm0, rr0, rr1);
		Dark.tri(rm0, rr1, rm1);
	}
	if (thorn) {
		// Hooked thorns jut out of both sides of the vine, raked back toward its foot.
		for (int k = 1; k < Steps; k++) {
			const Vec root = k % 2 == 0 ? left[k] : right[k];
			Vec out = root - spine[k];
			out = out * (1 / std::max(Length(out), 0.01F));
			const Vec along = spine[k + 1] - spine[k];
			const Vec tip = root + out * (crystal.width * 0.75F * (1.2F - static_cast<float>(k) / Steps)) - along * 0.25F;
			Dark.tri(vertex(root - along * 0.2F, shade), vertex(root + along * 0.35F, face), vertex(tip, lit));
		}
		return;
	}
	// A dull sheen down its lit side and a glint on the point while it's fresh.
	SoftLine(Glowing, right[1], right[Steps - 1], 1.4F, lit, lit, 0.08F, 0.2F + 0.2F * fresh);
	if (fresh > 0)
		SoftDisc(Glowing, spine[Steps], 2 + fresh * 5, { 255, 250, 235 }, 0.35F * fresh, false);
}

/** @brief A solid four-cornered face of something standing on the floor, shaded from a to b. */
void DarkQuad(Vec a, Vec b, Vec c, Vec d, Rgb ca, Rgb cb, float alpha)
{
	const int va = Dark.add(ToScreen(a), ca, alpha);
	const int vb = Dark.add(ToScreen(b), cb, alpha);
	const int vc = Dark.add(ToScreen(c), cb, alpha);
	const int vd = Dark.add(ToScreen(d), ca, alpha);
	Dark.tri(va, vb, vc);
	Dark.tri(va, vc, vd);
}

/** @brief A bloated seed pod: a swollen green bulb on splayed leaves, throbbing, with venom glowing in its veins. */
void DrawPod(const IceSpikeFx &fx, const Crystal &crystal, float t)
{
	const float local = t - crystal.delay;
	if (local <= 0)
		return;
	const SpikePalette pal = PaletteOf(fx.kind);
	const Colours venom = ColoursOf(Element::Poison);
	const float pulse = std::sin(AmbientTime * 0.009F + fx.pos.x * 0.37F);
	const float rise = std::min(EaseOutBack(local / 180.F), 1.1F);
	const float r = crystal.width * 0.5F * rise * (1 + 0.07F * pulse);
	const Vec base = fx.pos + crystal.base;
	const Vec body = base + Vec { 0, -r * 0.85F };
	SoftDisc(GroundDark, base, r * 1.5F, pal.ground, 0.55F, true);
	for (int i = 0; i < 5; i++) {
		const float angle = 2 * Pi * i / 5 + 0.3F;
		SoftLine(Dark, base, base + Vec { std::cos(angle) * r * 1.5F, std::sin(angle) * r * 0.7F }, r * 0.55F, pal.shade, pal.dirt, 0.95F, 0.7F);
	}
	SoftDisc(Dark, body, r, pal.shade, 0.97F, false, 0.95F);
	SoftDisc(Dark, body + Vec { r * 0.12F, -r * 0.14F }, r * 0.84F, pal.face, 0.97F, false, 0.7F);
	SoftDisc(Dark, body + Vec { r * 0.32F, -r * 0.38F }, r * 0.36F, pal.lit, 0.75F, false);
	const float glow = 0.45F + 0.25F * pulse;
	for (int i = 0; i < 4; i++) {
		const float angle = -Pi / 2 + (static_cast<float>(i) - 1.5F) * 0.55F;
		SoftLine(Glowing, body + Vec { 0, r * 0.7F }, body + Vec { std::cos(angle) * r * 0.85F, std::sin(angle) * r * 0.85F }, 1.8F, venom.mid, venom.core, 0.25F * glow, 0.6F * glow);
	}
	SoftDisc(Glowing, body, r * 1.4F, venom.mid, 0.12F * glow, false);
}

/** @brief A squat iron gas canister: dark banded sides, a nozzle on top and a green light blinking on it. */
void DrawCanister(const IceSpikeFx &fx, const Crystal &crystal, float t)
{
	const float local = t - crystal.delay;
	if (local <= 0)
		return;
	const SpikePalette pal = PaletteOf(fx.kind);
	const Colours venom = ColoursOf(Element::Poison);
	const float rise = std::min(EaseOutBack(local / 140.F), 1.05F);
	const float w = crystal.width * 0.5F;
	const float h = crystal.height * rise;
	const Vec base = fx.pos + crystal.base;
	const Vec top = base + Vec { 0, -h };
	SoftDisc(GroundDark, base, w * 1.8F, pal.ground, 0.55F, true);
	SoftDisc(Dark, base, w, pal.shade, 0.97F, true, 0.97F);
	DarkQuad(base + Vec { -w, 0 }, base, top, top + Vec { -w, 0 }, pal.shade, pal.face, 0.97F);
	DarkQuad(base, base + Vec { w, 0 }, top + Vec { w, 0 }, top, pal.face, pal.lit, 0.97F);
	for (const float band : { 0.25F, 0.7F })
		SoftLine(Dark, base + Vec { -w, -h * band }, base + Vec { w, -h * band }, 3, pal.shade, pal.shade, 0.9F, 0.9F);
	SoftDisc(Dark, top, w, pal.face, 0.97F, true, 0.97F);
	SoftDisc(Dark, top, w * 0.55F, pal.shade, 0.9F, true, 0.8F);
	SoftLine(Dark, top, top + Vec { 0, -7 }, 4, pal.shade, pal.face, 0.97F, 0.97F);
	// The light blinks while it waits for something to wander close.
	constexpr float period = 700;
	const float blink = std::fmod(AmbientTime + fx.pos.x * 13, period) < period * 0.25F ? 1.F : 0.2F;
	SoftDisc(Glowing, top + Vec { 0, -8 }, 3, venom.core, 0.9F * blink, false);
	SoftDisc(Glowing, top + Vec { 0, -8 }, 12, venom.mid, 0.3F * blink, false);
	SoftLine(Glowing, base + Vec { -w * 0.7F, -h * 0.48F }, base + Vec { w * 0.7F, -h * 0.48F }, 2, venom.mid, venom.mid, 0.35F, 0.35F);
}

/** @brief A plague effigy: a gnarled stake with a crossbar of rags and a skull on top whose eyes glow green. */
void DrawEffigy(const IceSpikeFx &fx, const Crystal &crystal, float t)
{
	const float local = t - crystal.delay;
	if (local <= 0)
		return;
	const SpikePalette pal = PaletteOf(fx.kind);
	const Colours venom = ColoursOf(Element::Poison);
	const float rise = std::min(EaseOutBack(local / 220.F), 1.04F);
	const float h = crystal.height * rise;
	const float w = crystal.width * 0.5F;
	const Vec base = fx.pos + crystal.base;
	const Vec top = base + Vec { crystal.lean.x * h, -h };
	SoftDisc(GroundDark, base, 20, pal.ground, 0.6F, true);
	DarkQuad(base + Vec { -w, 0 }, base, top, top + Vec { -w * 0.6F, 0 }, pal.shade, pal.face, 0.97F);
	DarkQuad(base, base + Vec { w, 0 }, top + Vec { w * 0.6F, 0 }, top, pal.face, pal.lit, 0.97F);
	// The crossbar, lashed on, with rags hanging and stirring.
	const Vec bar = base + Vec { crystal.lean.x * h * 0.72F, -h * 0.72F };
	const Vec barL = bar + Vec { -16, 2 };
	const Vec barR = bar + Vec { 16, -2 };
	SoftLine(Dark, barL, barR, 5, pal.shade, pal.face, 0.97F, 0.97F);
	for (int i = 0; i < 4; i++) {
		const float along = (static_cast<float>(i) + 0.5F) / 4;
		const Vec from = barL + (barR - barL) * along;
		const float sway = 2.5F * std::sin(AmbientTime * 0.003F + static_cast<float>(i) * 1.7F);
		SoftLine(Dark, from, from + Vec { sway, 12.F + 5.F * static_cast<float>(i % 2) }, 4, { 46, 40, 28 }, { 30, 26, 18 }, 0.9F, 0.2F);
	}
	// The skull, and its eyes burning green.
	const Vec skull = top + Vec { 0, -7 };
	SoftDisc(Dark, skull + Vec { 0, 6 }, 4.5F, { 140, 130, 104 }, 0.97F, false, 0.9F);
	SoftDisc(Dark, skull, 8, { 150, 140, 112 }, 0.97F, false, 0.95F);
	SoftDisc(Dark, skull + Vec { 1.5F, -2 }, 5.5F, { 214, 204, 172 }, 0.85F, false, 0.4F);
	const float pulse = 0.75F + 0.25F * std::sin(AmbientTime * 0.006F + fx.pos.y);
	for (const float side : { -3.F, 3.F }) {
		const Vec eye = skull + Vec { side, 0.5F };
		SoftDisc(Dark, eye, 2.3F, { 16, 14, 8 }, 1, false, 1);
		SoftDisc(Glowing, eye, 2.4F, venom.core, 0.95F * pulse, false);
		SoftDisc(Glowing, eye, 8, venom.mid, 0.35F * pulse, false);
	}
}

void DrawIceSpikes()
{
	const Colours cold = ColoursOf(Element::Cold);
	for (const IceSpikeFx &fx : IceSpikes) {
		if (!fx.erupted)
			continue;
		const float t = fx.age - fx.wait;
		if (fx.kind != SpikeKind::Ice) {
			// The earth is torn open in dark cracks round it, which fade once the bone has crumbled.
			const float fade = 1 - std::clamp((t - fx.stand) / BoneLinger, 0.F, 1.F);
			const float grown = EaseOut(t / 200.F);
			const SpikePalette pal = PaletteOf(fx.kind);
			SoftDisc(GroundDark, fx.pos, TileRadius * (fx.kind == SpikeKind::Cage ? 1.25F : 0.8F) * fx.size * (0.4F + 0.6F * grown), pal.ground, 0.4F * fade, true);
			for (const FrostLine &line : fx.frost) {
				const float shown = std::clamp((grown - line.from) / std::max(0.25F, 1 - line.from), 0.F, 1.F);
				if (shown <= 0)
					continue;
				const float span = shown * static_cast<float>(line.points.size() - 1);
				for (size_t s = 0; s + 1 < line.points.size() && static_cast<float>(s) < span; s++) {
					const float f = std::min(1.F, span - static_cast<float>(s));
					const float taper = 1 - static_cast<float>(s) / static_cast<float>(line.points.size());
					const Vec w0 = fx.pos + line.points[s];
					const Vec w1 = fx.pos + line.points[s] + (line.points[s + 1] - line.points[s]) * f;
					const float width = (line.points.size() == 2 ? 1.F : 2.2F) * (0.5F + 0.5F * taper);
					SoftLine(GroundDark, w0, w1, width, pal.crack, pal.crack, 0.6F * fade, 0.45F * fade);
				}
			}
			DrawIceChunks(fx);
			if (!fx.shattered) {
				for (const Crystal &crystal : fx.crystals) {
					switch (fx.kind) {
					case SpikeKind::Pod: DrawPod(fx, crystal, t); break;
					case SpikeKind::Canister: DrawCanister(fx, crystal, t); break;
					case SpikeKind::Effigy: DrawEffigy(fx, crystal, t); break;
					default: DrawBoneSpike(fx, crystal, t); break;
					}
				}
			}
			continue;
		}

		// Rime whitens the ground and frost grows out over it in feathered branches, glinting, then melts away.
		const float frost = (1 - std::clamp((t - IceSpikeStand) / IceSpikeFrost, 0.F, 1.F));
		const float grown = EaseOut(t / 260.F);
		SoftDisc(GroundDark, fx.pos, TileRadius * 1.15F * fx.size * (0.4F + 0.6F * grown), { 205, 228, 248 }, 0.3F * frost, true);
		for (size_t i = 0; i < fx.frost.size(); i++) {
			const FrostLine &line = fx.frost[i];
			const float shown = std::clamp((grown - line.from) / std::max(0.25F, 1 - line.from), 0.F, 1.F);
			if (shown <= 0)
				continue;
			const float glint = 0.75F + 0.25F * std::sin(AmbientTime * 0.007F + static_cast<float>(i) * 2.3F);
			const float span = shown * static_cast<float>(line.points.size() - 1);
			for (size_t s = 0; s + 1 < line.points.size() && static_cast<float>(s) < span; s++) {
				const float f = std::min(1.F, span - static_cast<float>(s));
				const float taper = 1 - static_cast<float>(s) / static_cast<float>(line.points.size());
				const Vec w0 = fx.pos + line.points[s];
				const Vec w1 = fx.pos + line.points[s] + (line.points[s + 1] - line.points[s]) * f;
				const bool twig = line.points.size() == 2;
				const float width = (twig ? 1.F : 1.9F) * (0.5F + 0.5F * taper);
				SoftLine(Ground, w0, w1, width * 2.6F, cold.mid, cold.mid, 0.16F * frost, 0.12F * frost);
				SoftLine(Ground, w0, w1, width, { 225, 242, 255 }, cold.core, 0.5F * frost * glint, 0.35F * frost * glint);
			}
			if (shown >= 1 && line.points.size() > 2 && std::sin(AmbientTime * 0.004F + static_cast<float>(i) * 3.1F) > 0.92F)
				SoftDisc(Ground, fx.pos + line.points.back(), 3, { 255, 255, 255 }, 0.8F * frost, false);
		}

		DrawIceChunks(fx);
		// Once it shatters the crystals are gone: their pieces carry on as chunks.
		if (fx.shattered)
			continue;
		const float gone = 0;
		const float alpha = 1;
		for (const Crystal &crystal : fx.crystals) {
			const float local = t - crystal.delay;
			if (local <= 0)
				continue;
			// They punch up fast and overshoot a little, like they were forced out of the earth.
			const float h = crystal.height * EaseOutBack(local / IceSpikeRise) * (1 - gone * 0.3F);
			const float w = crystal.width;
			const Vec base = fx.pos + crystal.base;
			const Vec up = crystal.lean + Vec { 0, -1 };
			const Vec tip = base + up * h;
			// A six-sided pillar seen from above the front: three faces show, narrowing a little, then a faceted point.
			const float neck = h * 0.74F;
			const float taper = 0.82F;
			const Vec bl = base + Vec { -w * 0.5F, -w * 0.06F };
			const Vec bm1 = base + Vec { -w * 0.17F, w * 0.17F };
			const Vec bm2 = base + Vec { w * 0.2F, w * 0.15F };
			const Vec br = base + Vec { w * 0.5F, -w * 0.04F };
			const auto raise = [&](Vec p) { return base + (p - base) * taper + up * neck; };
			const Vec tl = raise(bl);
			const Vec tm1 = raise(bm1);
			const Vec tm2 = raise(bm2);
			const Vec tr = raise(br);
			const float hot = std::max(0.F, 1 - local / 220.F);
			const Rgb shadow = Mix({ 22, 60, 120 }, cold.core, hot * 0.4F);
			const Rgb face = Mix({ 70, 145, 215 }, cold.core, hot * 0.4F);
			const Rgb lit = Mix({ 165, 215, 250 }, { 255, 255, 255 }, hot);
			const auto quad = [&](Vec a, Vec b, Vec c, Vec d, Rgb ca, Rgb cb, float al) {
				const int va = Dark.add(ToScreen(a), ca, al);
				const int vb = Dark.add(ToScreen(b), ca, al);
				const int vc = Dark.add(ToScreen(c), cb, al);
				const int vd = Dark.add(ToScreen(d), cb, al);
				Dark.tri(va, vb, vc);
				Dark.tri(va, vc, vd);
			};
			const auto tri = [&](Vec a, Vec b, Vec c, Rgb colour, float al) {
				Dark.tri(Dark.add(ToScreen(a), colour, al), Dark.add(ToScreen(b), colour, al), Dark.add(ToScreen(c), colour, al));
			};
			// The ice is see-through near the ground and clearer toward the top.
			quad(bl, bm1, tm1, tl, shadow, Mix(shadow, face, 0.3F), 0.78F * alpha);
			quad(bm1, bm2, tm2, tm1, face, Mix(face, lit, 0.35F), 0.82F * alpha);
			quad(bm2, br, tr, tm2, Mix(face, lit, 0.4F), lit, 0.8F * alpha);
			tri(tl, tm1, tip, Mix(shadow, face, 0.5F), 0.86F * alpha);
			tri(tm1, tm2, tip, Mix(face, lit, 0.6F), 0.88F * alpha);
			tri(tm2, tr, tip, lit, 0.9F * alpha);

			// Cold light inside it, and white light caught along its edges and point.
			SoftLine(Glowing, base + up * (h * 0.3F), base + up * (h * 0.85F), w * 0.5F, cold.mid, cold.core, (0.08F + hot * 0.25F) * alpha, 0.1F * alpha);
			SoftLine(Glowing, bm1, tm1, 1.6F, lit, lit, 0.15F * alpha, 0.45F * alpha);
			SoftLine(Glowing, bm2, tm2, 1.8F, lit, lit, 0.2F * alpha, 0.6F * alpha);
			SoftLine(Glowing, tm2, tip, 2, lit, { 255, 255, 255 }, 0.6F * alpha, 0.85F * alpha);
			SoftLine(Glowing, tm1, tip, 1.4F, lit, lit, 0.3F * alpha, 0.6F * alpha);
			SoftLine(Glowing, br, tr, 1.4F, cold.core, lit, 0.15F * alpha, 0.4F * alpha);
			SoftDisc(Glowing, tip, 3 + hot * 8, { 230, 248, 255 }, (0.3F + hot * 0.5F) * alpha, false);
			SoftDisc(Glowing, base, w * 0.6F, cold.mid, (0.03F + hot * 0.1F) * alpha, true);
		}
	}
}

/** @brief Where a point of a sweep lies: on a level circle for a slash or a spin, on an upright circle along the facing for a chop (angle 0 straight up, Pi/2 straight ahead). */
Vec SweepPoint(const Sweep &sweep, float radius, float angle)
{
	if (sweep.kind == SweepKind::Flat)
		return OnGround(sweep.pos, radius, angle) + Vec { 0, -sweep.tilt * std::sin(angle - sweep.facing) };
	if (sweep.kind != SweepKind::Chop)
		return OnGround(sweep.pos, radius, angle);
	const Vec ahead { std::cos(sweep.facing), std::sin(sweep.facing) * 0.5F };
	return sweep.pos + ahead * (std::sin(angle) * radius) + Vec { 0, -std::cos(angle) * radius };
}

void DrawSweeps()
{
	for (const Sweep &sweep : Sweeps) {
		if (sweep.age < 0)
			continue;
		const float t = sweep.age / sweep.life;
		// A crescent smear left in the air by the blade: thickest in the middle of the arc, tapered to points at
		// both ends, bright at its outer edge and fading towards the inside. It blends over the world rather than
		// glowing, so a plain steel blade reads as a cut, not an electric arc.
		const float fade = (1 - t * t) * sweep.alpha;
		const float thickness = sweep.radius * (sweep.thickness > 0 ? sweep.thickness : (sweep.heavy ? 0.5F : 0.36F));
		const bool elemental = sweep.element != Element::Physical;
		const bool imbued = !elemental && sweep.imbued != Element::Physical;
		const Colours tint = ColoursOf(sweep.imbued);
		const Rgb rim = elemental ? sweep.colours.core : (sweep.blunt ? Rgb { 222, 212, 192 } : Rgb { 245, 245, 250 });
		const Rgb body = elemental ? sweep.colours.mid : (sweep.blunt ? Rgb { 150, 138, 118 } : Rgb { 175, 180, 192 });
		// Where along the smear each point is (u from its tail to its head): its angle, strength and width, or false
		// where there's nothing to draw.
		const float head = EaseOut(std::min(t * 1.8F, 1.F));
		const float tailLag = sweep.heavy ? 0.85F : 0.7F;
		// A spin's head goes round and round, slowing a little at the end; its smear trails a fixed arc behind it. It
		// turns the way a right-handed swing carries on round, to the hero's left, as the hero turns (see TurnWithSpin).
		const float spinTravel = 2 * Pi * sweep.turns * t * (1.35F - 0.35F * t);
		const float spinHead = sweep.facing - spinTravel;
		auto sample = [&](float u, float &angle, float &alpha, float &width) {
			if (sweep.kind == SweepKind::Spin) {
				const float back = sweep.span * (1 - u);
				if (back > spinTravel)
					return false;
				angle = spinHead + back;
				const float taper = u < 0.85F ? u / 0.85F : (1 - u) / 0.15F;
				alpha = std::pow(taper, 0.8F) * fade;
				width = std::max(thickness * taper, 1.5F);
				return true;
			}
			if (u > head + 0.001F || u < head - tailLag - 0.001F)
				return false;
			// How far behind the blade's edge this point is (0 at the edge), and the crescent's taper.
			const float behind = std::clamp((head - u) / tailLag, 0.F, 1.F);
			const float taper = std::pow(std::sin(Pi * u), 0.7F);
			alpha = (1 - behind) * (1 - behind) * fade * (0.35F + 0.65F * taper);
			width = std::max(thickness * taper * (1 - behind * 0.5F), 1.5F);
			// A level sweep comes round from the hero's right (Curtis 2026-10-22: "right-handed, so the swing effect
			// should go from right to left"); a backhand goes back the other way.
			if (sweep.kind == SweepKind::Chop)
				angle = -Pi * 0.3F + sweep.span * u;
			else if (sweep.reverse)
				angle = sweep.facing - sweep.span / 2 + sweep.span * u;
			else
				angle = sweep.facing + sweep.span / 2 - sweep.span * u;
			return true;
		};
		const int steps = sweep.kind == SweepKind::Spin ? 36 : 28;
		int previous[3] = { -1, -1, -1 };
		int previousGlow[2] = { -1, -1 };
		for (int i = 0; i <= steps; i++) {
			const float u = static_cast<float>(i) / steps;
			float angle;
			float alpha;
			float width;
			if (!sample(u, angle, alpha, width)) {
				previous[0] = -1;
				previousGlow[0] = -1;
				continue;
			}
			const Vec outer = ToScreen(SweepPoint(sweep, sweep.radius, angle));
			const Vec edge = ToScreen(SweepPoint(sweep, sweep.radius - std::min(2.F, width * 0.3F), angle));
			const Vec inner = ToScreen(SweepPoint(sweep, sweep.radius - width, angle));
			const int v[3] = { Dark.add(outer, rim, alpha * 0.85F), Dark.add(edge, rim, std::min(alpha * 1.15F, 1.F)), Dark.add(inner, body, alpha * 0.15F) };
			if (previous[0] >= 0) {
				Dark.tri(previous[0], v[0], previous[1]);
				Dark.tri(previous[1], v[0], v[1]);
				Dark.tri(previous[1], v[1], previous[2]);
				Dark.tri(previous[2], v[1], v[2]);
			}
			std::copy(std::begin(v), std::end(v), std::begin(previous));
			// A faint sheen on the edge; elemental blades glow properly in their element's colour, and a weapon's added
			// element only tints the sheen.
			const float glow = alpha * (elemental ? 0.55F : (imbued ? 0.16F : (sweep.blunt ? 0.06F : 0.18F)));
			const Vec glowInner = ToScreen(SweepPoint(sweep, sweep.radius - width * 0.6F, angle));
			const int g[2] = { Glowing.add(edge, elemental ? sweep.colours.mid : (imbued ? tint.mid : rim), glow), Glowing.add(glowInner, sweep.colours.edge, 0) };
			if (previousGlow[0] >= 0) {
				Glowing.tri(previousGlow[0], g[0], previousGlow[1]);
				Glowing.tri(previousGlow[1], g[0], g[1]);
			}
			std::copy(std::begin(g), std::end(g), std::begin(previousGlow));
		}
		if (!imbued)
			continue;
		// The weapon's added element (Curtis 2026-10-22: lightning on his staff was "far too in-your-face"): only faint
		// flickers along the edge as it passes, a different few every 40 ms, never a shape of their own.
		uint32_t seed = sweep.seed ^ (static_cast<uint32_t>(AmbientTime / 40) * 2654435761U);
		for (int i = 0; i < 5; i++) {
			const float u = SeededRandom(seed);
			float angle;
			float alpha;
			float width;
			if (!sample(u, angle, alpha, width) || alpha < 0.25F)
				continue;
			const Vec at = SweepPoint(sweep, sweep.radius - std::min(2.F, width * 0.3F), angle);
			switch (sweep.imbued) {
			case Element::Lightning:
				// Now and then a tiny arc jumps off the edge.
				if (SeededRandom(seed) < 0.45F) {
					const float a = SeededRandom(seed) * 2 * Pi;
					const Vec end = at + Vec { std::cos(a), std::sin(a) * 0.7F } * (4 + 5 * SeededRandom(seed));
					Filament(Jag(at, end, 2, 1.5F, seed), 0.8F, tint, 0.5F * alpha, 0.4F * alpha, 0.1F * alpha);
				}
				break;
			case Element::Fire:
				// A few small embers licking up off it.
				SoftDisc(Glowing, at + Vec { (SeededRandom(seed) - 0.5F) * 4, -SeededRandom(seed) * 5 }, 1.5F, tint.mid, 0.45F * alpha, false);
				break;
			default:
				// A glint of frost here and there.
				SoftDisc(Glowing, at, 1.3F, tint.core, 0.5F * alpha * SeededRandom(seed), false);
				break;
			}
		}
	}
}

/** @brief A small procedural rune: a few strokes inside a box, the same strokes for the same seed. */
void DrawGlyph(Vec centre, float size, float angle, uint32_t seed, Rgb colour, float alpha)
{
	const Vec ax { std::cos(angle), std::sin(angle) * 0.5F };
	const Vec ay { -std::sin(angle) * 0.5F, std::cos(angle) * 0.25F };
	auto at = [&](float u, float v) { return centre + ax * (u * size) + ay * (v * size * 2); };
	const int strokes = 3 + static_cast<int>(SeededRandom(seed) * 3);
	// Points on a 3x3 grid make the strokes look carved rather than scribbled.
	auto grid = [&]() { return static_cast<float>(static_cast<int>(SeededRandom(seed) * 3)) - 1.F; };
	float u = 0;
	float v = -1;
	for (int i = 0; i < strokes; i++) {
		const float nu = grid();
		const float nv = grid();
		if (nu == u && nv == v)
			continue;
		SoftLine(Glowing, at(u, v), at(nu, nv), 2.2F, colour, colour, alpha, alpha);
		u = nu;
		v = nv;
	}
}

/** @brief The loot filter's beams: a tall soft column of light with a bright thread down its middle and a pool at its foot. */
void DrawLootBeams()
{
	for (const LootBeamFx &beam : LootBeams) {
		const float shimmer = 0.85F + (0.15F * std::sin((AmbientTime * 0.004F) + beam.phase));
		const float a = beam.alpha * shimmer;
		const Rgb core = Mix(beam.colour, { 255, 255, 255 }, 0.6F);
		const Vec foot = beam.pos;
		const Vec top = foot - Vec { 0, 300 };
		SoftDisc(Ground, foot, 18, beam.colour, 0.35F * a, true);
		SoftLine(Glowing, foot, top, 16, beam.colour, beam.colour, 0.22F * a, 0);
		SoftLine(Glowing, foot, top, 6, beam.colour, beam.colour, 0.6F * a, 0);
		SoftLine(Glowing, foot, top - Vec { 0, -60 }, 1.8F, core, core, 0.8F * a, 0);
	}
}

void DrawBeams()
{
	for (const Beam &beam : Beams) {
		const float t = beam.age / beam.life;
		// Slams down in an instant, holds, then thins out and fades from the top.
		const float in = EaseOut(beam.age / 110.F);
		const float out = 1 - std::clamp((t - 0.3F) / 0.7F, 0.F, 1.F);
		const float alpha = in * out;
		const float w = beam.width * (0.5F + 0.5F * out) * (1 + 0.08F * std::sin(beam.age * 0.04F));
		const Colours &c = beam.colours;
		// The pillar rises from just over the hero's head, so the hero stays in sight inside a faint sheath of it.
		const Vec base = beam.pos - Vec { 0, 70 };
		const Vec top = beam.pos - Vec { 0, beam.height * (0.6F + 0.4F * in) };
		SoftLine(Glowing, beam.pos, base, w * 2.2F, c.edge, c.mid, 0.12F * alpha, 0.3F * alpha);
		SoftLine(Glowing, base, top, w * 2.6F, c.edge, c.edge, 0.4F * alpha, 0);
		SoftLine(Glowing, base, top, w, c.mid, c.mid, 0.85F * alpha, 0.1F * alpha);
		SoftLine(Glowing, base, top, w * 0.25F, c.core, c.core, 0.85F * alpha, 0.2F * alpha);
		SoftDisc(Glowing, base, w * 0.9F, c.core, 0.5F * alpha, false);
		SoftDisc(Glowing, beam.pos, w * 2.2F, c.mid, 0.5F * alpha, true);
	}
}

void DrawSigils()
{
	for (const SigilFx &sigil : Sigils) {
		const float charge = sigil.life - 350;
		const float t = sigil.age / charge;
		const float draw = EaseOut(sigil.age / 450.F);
		const float exploding = sigil.age > charge ? (sigil.age - charge) / 350.F : 0.F;
		const float alpha = exploding > 0 ? 1 - exploding : 1;
		// Pulses faster as it nears the end, like a fuse.
		const float pulse = 0.75F + 0.25F * std::sin(sigil.age * (0.006F + 0.02F * std::min(t, 1.F)));
		const float r = sigil.radius * (1 + exploding * 0.15F);
		const float spin = sigil.age * 0.00035F;
		const Colours &c = sigil.colours;
		const uint32_t seed = sigil.seed;

		// The glowing floor inside the circle, brighter as it charges.
		if (sigil.floor) {
			SoftDisc(Ground, sigil.pos, r * 1.05F, c.edge, (0.10F + 0.25F * std::min(t, 1.F)) * alpha * draw, true);
			SoftDisc(GroundDark, sigil.pos, r * 0.98F, { 10, 5, 15 }, 0.3F * alpha * draw, true);
		} else {
			// Only the rim glows, so the hero in the middle isn't washed out.
			SoftRing(Ground, sigil.pos, r * 0.93F, r * 0.25F, c.edge, 0.3F * alpha * draw, 0, 1);
		}

		// Outer double ring, drawn in around the circle.
		const int segments = 64;
		const int drawn = static_cast<int>(segments * draw);
		for (int i = 0; i < drawn; i++) {
			const float a0 = spin + 2 * Pi * i / segments;
			const float a1 = spin + 2 * Pi * (i + 1) / segments;
			SoftLine(Ground, OnGround(sigil.pos, r, a0), OnGround(sigil.pos, r, a1), 3, c.mid, c.mid, pulse * alpha, pulse * alpha);
			SoftLine(Ground, OnGround(sigil.pos, r, a0), OnGround(sigil.pos, r, a1), 12, c.mid, c.mid, 0.25F * pulse * alpha, 0.25F * pulse * alpha);
			SoftLine(Ground, OnGround(sigil.pos, r * 0.86F, a0), OnGround(sigil.pos, r * 0.86F, a1), 1.6F, c.core, c.core, 0.8F * alpha, 0.8F * alpha);
		}
		// Ticks between the rings.
		for (int i = 0; i < 48 && i < drawn * 48 / segments; i += 2) {
			const float a = spin + 2 * Pi * i / 48;
			SoftLine(Ground, OnGround(sigil.pos, r * 0.88F, a), OnGround(sigil.pos, r * 0.98F, a), 1.4F, c.core, c.core, 0.7F * alpha, 0.2F * alpha);
		}
		// Runes in a band, turning the other way, each lighting up as the circle charges.
		uint32_t glyphSeed = seed;
		for (int i = 0; i < sigil.glyphs; i++) {
			const float a = -spin * 1.6F + 2 * Pi * i / sigil.glyphs;
			const float lit = std::clamp(t * sigil.glyphs - i + 1, 0.25F, 1.F);
			const uint32_t own = glyphSeed + static_cast<uint32_t>(i) * 2654435761U;
			if (draw * sigil.glyphs < i)
				continue;
			DrawGlyph(OnGround(sigil.pos, r * 0.72F, a), r * 0.09F, a + Pi / 2, own | 1, lit >= 1 ? c.core : c.mid, lit * alpha);
		}
		// A star joining points on the inner circle, drawn last.
		if (draw >= 1) {
			const float starSpin = spin * 0.6F;
			const int points = sigil.star;
			const int skip = 2;
			for (int i = 0; i < points; i++) {
				const float a0 = starSpin + 2 * Pi * i / points;
				const float a1 = starSpin + 2 * Pi * ((i + skip) % points) / points;
				SoftLine(Ground, OnGround(sigil.pos, r * 0.58F, a0), OnGround(sigil.pos, r * 0.58F, a1), 2, c.mid, c.mid, 0.85F * pulse * alpha, 0.85F * pulse * alpha);
			}
			SoftRing(Ground, sigil.pos, r * 0.58F, 1.5F, c.core, 0.6F * alpha, 0, 1);
			SoftRing(Ground, sigil.pos, r * 0.2F, 2, c.core, pulse * alpha, 0, 1);
		}
		// Motes rising off the circle while it charges.
		if (exploding == 0 && NextRandom() % 100 < static_cast<uint32_t>(25 * Intensity())) {
			Particle p;
			p.pos = OnGround(sigil.pos, r * Random(0.2F, 1.F), Random(0, 2 * Pi));
			p.vz = Random(30, 70);
			p.life = Random(600, 1000);
			p.size0 = 2;
			p.size1 = 0.5F;
			p.c0 = c.core;
			p.c1 = c.edge;
			AddParticle(p);
		}
		if (exploding > 0)
			SoftRing(Ground, sigil.pos, r * (1 + exploding * 0.6F), 6, c.core, 1 - exploding, 0, 1);
	}
}

/** @brief A rune's strokes on a 0-8 grid (x to the right, y down from the rune's top), as "x,y x,y|x,y x,y" polylines; "ox,y" is a dot. */
struct RuneShape {
	std::string_view name;
	std::string_view strokes;
};

// clang-format off
// Traced from the Diablo II rune stones: the shapes of their carved glyphs, simplified to a few strokes each.
constexpr std::array<RuneShape, RuneCount> RuneShapes { {
	{ "El", "2,1 1,2 1,5 2,7 5,7 7,6|6,0 5,2 4,4|o5,5|7,1 7,3 6,5" },
	{ "Eld", "1,2 2,1 3,2 3,3 5,5 6,6 6,7 5,7|7,1 6,0 5,1 6,2 5,4 4,5 3,6 3,7 4,8" },
	{ "Tir", "1,3 3,2 2,4 3,6 4,7 5,6|4,6 5,1 6,6|8,2 7,3 7,5 6,6" },
	{ "Nef", "6,2 6,1 2,1 2,3 4,4 4,6 3,7 2,7 2,6|o6,6" },
	{ "Eth", "5,1 3,1 4,3 3,4 4,5 3,6 4,7|6,2 6,6|8,1 6,4 8,7" },
	{ "Ith", "4,0 3,2 2,4 3,5 2,7|5,2 4,4 5,6 4,7|6,0 7,2 7,4 6,5 7,7" },
	{ "Tal", "2,2 5,2 3,7 6,7 2,2|6,2 7,0 8,1|6,8 8,5|7,8 8,7" },
	{ "Ral", "3,2 2,4 3,6 4,7|6,0 7,2 6,4 5,6|3,6 5,6|4,6 4,8" },
	{ "Ort", "4,1 3,3 2,5 3,7 5,7 6,5 5,3 4,1|3,2 2,1 1,1 1,2|5,2 6,1 7,1 7,2" },
	{ "Thul", "2,1 3,1 2,7|2,7 5,4 5,7 7,3|6,3 7,3 7,4|1,6 4,4" },
	{ "Amn", "3,1 4,0 5,1 5,2 4,3 4,4 5,5 6,6|2,3 2,6 4,8 6,8 7,6 7,4" },
	{ "Sol", "2,1 3,3 4,5 5,3 7,1|4,5 4,6|1,6 7,6|2,6 2,7|3,6 3,7|5,6 5,7|6,6 6,7" },
	{ "Shael", "4,0 4,8|3,2 6,2|4,4 3,3 2,4 3,5 4,5|5,3 6,4" },
	{ "Dol", "2,0 6,5|6,0 2,5|3,4 2,6 3,8 5,8 7,6 6,4" },
	{ "Hel", "o4,4|3,1 5,1 6,2|7,3 7,5 6,6|5,7 3,7 2,6|1,5 1,3 2,2" },
	{ "Io", "4,0 4,8|3,0 4,1 5,0|3,6 5,6|2,2 1,4 2,6|6,2 7,4 6,6" },
	{ "Lum", "2,2 3,1 5,1 7,3 7,5 5,7 3,7 2,8|2,2 2,3 3,3" },
	{ "Ko", "2,1 2,6|1,3 3,3|4,0 4,8|7,2 6,1 5,2 6,4 7,6 6,7 5,7" },
	{ "Fal", "2,0 3,1 2,2 1,1 2,0|1,3 6,3|4,1 4,7 5,8|4,6 6,5 6,3" },
	{ "Lem", "1,3 4,3|2,2 1,3 2,4|4,1 4,8|6,0 7,1 6,4 6,8" },
	{ "Pul", "4,1 3,3 4,4 5,3 4,1|2,1 2,4 4,7 6,4 6,1|4,7 4,8" },
	{ "Um", "2,1 3,3 5,2 6,1|5,1 5,5 7,6 6,7|2,4 3,6 5,4" },
	{ "Mal", "2,1 3,3 4,4 6,2 6,0|1,4 3,5 4,4|4,4 4,6|o4,7" },
	{ "Ist", "2,0 1,3 3,6 4,8|6,0 6,2 4,4 4,8|5,3 7,4 8,3" },
	{ "Gul", "2,0 4,3 7,7|4,3 1,7|3,7 4,5 5,7 3,7" },
	{ "Vex", "3,2 4,3 4,5 3,6 2,5 2,3 3,2|4,4 6,2 7,0|7,0 6,4 7,7|5,7 7,6" },
	{ "Ohm", "3,0 4,2 6,2 7,1|3,2 3,3 5,4 7,3|4,4 4,6 6,7 6,6" },
	{ "Lo", "4,0 4,3 2,6|4,3 6,6|2,1 1,3 2,4 3,3|6,1 7,3 6,4 5,3|3,8 4,6 5,8 3,8" },
	{ "Sur", "2,2 3,1 6,1 6,2|4,1 4,8|4,4 6,4 7,6 6,8" },
	{ "Ber", "3,0 3,8|7,0 7,5|3,4 7,4|5,1 4,3 6,3 5,1|7,5 6,6 7,7" },
	{ "Jah", "2,0 2,8|7,0 7,8|2,2 7,5|7,2 2,5|o4,7" },
	{ "Cham", "3,0 3,8|3,0 7,1 3,4 7,6 3,8" },
	{ "Zod", "2,1 5,1 2,5 6,5|6,0 7,1 6,2|o3,7|o5,7" },
} };
// clang-format on

using Polyline = std::vector<Vec>;

/** @brief A rune's strokes in a unit box (0 to 1, y down), read once from RuneShapes. */
const std::vector<Polyline> &RuneStrokes(size_t rune)
{
	static std::array<std::vector<Polyline>, RuneCount> cache;
	static std::array<bool, RuneCount> read {};
	std::vector<Polyline> &strokes = cache[rune];
	if (read[rune])
		return strokes;
	read[rune] = true;
	std::string_view text = RuneShapes[rune].strokes;
	Polyline line;
	while (!text.empty()) {
		const char ch = text.front();
		if (ch == '|') {
			if (line.size() >= 2)
				strokes.push_back(line);
			line.clear();
			text.remove_prefix(1);
			continue;
		}
		if (ch == ' ') {
			text.remove_prefix(1);
			continue;
		}
		const bool dot = ch == 'o';
		if (dot)
			text.remove_prefix(1);
		// "x,y" with single digits.
		if (text.size() < 3)
			break;
		const Vec at { static_cast<float>(text[0] - '0') / 8, static_cast<float>(text[2] - '0') / 8 };
		text.remove_prefix(3);
		if (!dot) {
			line.push_back(at);
			continue;
		}
		// A dot is a tiny ring.
		Polyline ring;
		for (int i = 0; i <= 6; i++)
			ring.push_back(at + Vec { std::cos(2 * Pi * i / 6), std::sin(2 * Pi * i / 6) } * 0.06F);
		strokes.push_back(ring);
	}
	if (line.size() >= 2)
		strokes.push_back(line);
	return strokes;
}

/** @brief Ground space (centred on the circle, y not yet halved for the view) to the world. */
Vec RitualToWorld(const RitualFx &fx, Vec g)
{
	return fx.pos + Vec { g.x, g.y * 0.5F };
}

Vec RitualPoint(float radius, float angle)
{
	return { std::cos(angle) * radius, std::sin(angle) * radius };
}

/** @brief How far round from the front (0) to the back (1) a point of the circle lies; the burn and the ring both run this way. */
float RitualSide(Vec g)
{
	float a = std::atan2(g.y, g.x) - Pi / 2;
	while (a > Pi)
		a -= 2 * Pi;
	while (a < -Pi)
		a += 2 * Pi;
	return std::abs(a) / Pi;
}

/**
 * @brief Whether something stands over the floor at a point of the world this frame (a hero, a towner, a chest, a
 * fountain), so that flames and sparks rising from there belong behind it. Black shadows don't count.
 */
bool FloorHidden(Vec world)
{
	if (!FloorFresh || FloorSurface == nullptr)
		return false;
	const Surface surface = WorldBackBuffer();
	if (surface.w() != FloorSurface->w || surface.h() != FloorSurface->h)
		return false;
	const Vec s = ToScreen(world);
	int hits = 0;
	for (int dy = -2; dy <= 2; dy += 2) {
		for (int dx = -2; dx <= 2; dx += 2) {
			const int x = static_cast<int>(s.x) + dx;
			const int y = static_cast<int>(s.y) + dy;
			if (x < 0 || y < 0 || x >= surface.w() || y >= surface.h())
				continue;
			const uint8_t now = *surface.at(x, y);
			const uint8_t bare = static_cast<const uint8_t *>(FloorSurface->pixels)[static_cast<ptrdiff_t>(y) * FloorSurface->pitch + x];
			if (now != bare && now != 0)
				hits++;
		}
	}
	return hits >= 3;
}

/** @brief A number from 0 to 1 that depends only on a and b, for effects that look the same every frame without state. */
float Hash01(uint32_t a, uint32_t b)
{
	uint32_t h = (a * 2654435761U) ^ ((b + 0x9E3779B9U) * 2246822519U);
	h ^= h >> 15;
	h *= 2246822519U;
	h ^= h >> 13;
	h *= 3266489917U;
	h ^= h >> 16;
	return static_cast<float>(h & 0xFFFFFF) / static_cast<float>(0xFFFFFF);
}

/** @brief A soft blob, bright in the middle and fading to its edge, rx wide and ry tall. */
void SoftBlob(Batch &batch, Vec centre, float rx, float ry, Rgb colour, float alpha)
{
	const Vec c = ToScreen(centre);
	rx *= CameraScale;
	ry *= CameraScale;
	if (rx < 0.3F || ry < 0.3F || alpha <= 0)
		return;
	constexpr int Segments = 12;
	const int middle = batch.add(c, colour, alpha);
	const int first = static_cast<int>(batch.vertices.size());
	for (int i = 0; i < Segments; i++) {
		const float angle = 2 * Pi * i / Segments;
		batch.add(c + Vec { std::cos(angle) * rx, std::sin(angle) * ry }, colour, 0);
	}
	for (int i = 0; i < Segments; i++)
		batch.tri(middle, first + i, first + (i + 1) % Segments);
}

/** @brief A closed outline going clockwise from its first point, with each point's outward normal and how far round it is. */
struct Outline {
	std::vector<Vec> points;
	std::vector<Vec> normals;
	/** @brief Distance from the first point the shorter way round, as a share of half the length, 0 to 1. */
	std::vector<float> reach;

	void finish()
	{
		const size_t n = points.size();
		normals.resize(n);
		reach.resize(n);
		std::vector<float> along(n + 1, 0);
		for (size_t i = 0; i < n; i++) {
			const Vec tangent = points[(i + 1) % n] - points[(i + n - 1) % n];
			const float length = std::max(Length(tangent), 0.001F);
			normals[i] = Vec { tangent.y, -tangent.x } * (1 / length);
			along[i + 1] = along[i] + Length(points[(i + 1) % n] - points[i]);
		}
		const float total = along[n];
		for (size_t i = 0; i < n; i++)
			reach[i] = std::min(along[i], total - along[i]) / (total / 2);
	}
};

/**
 * @brief The outline as one unbroken soft band, pushed out along its normals by offset, drawn only as far round as shown
 * (0 to 1, both ways from the first point at once). waver makes its brightness crawl along it like burning.
 */
void StrokeOutline(Batch &batch, const Outline &outline, float offset, float width, Rgb colour, float alpha, float shown, uint32_t seed, float waver)
{
	const size_t n = outline.points.size();
	const int first = static_cast<int>(batch.vertices.size());
	for (size_t i = 0; i < n; i++) {
		const Vec p = outline.points[i];
		const Vec normal = outline.normals[i];
		const float a = alpha * (1 - waver + waver * SmoothNoise(seed, static_cast<float>(i) * 0.45F + AmbientTime * 0.006F));
		batch.add(ToScreen(p + normal * (offset + width / 2)), colour, 0);
		batch.add(ToScreen(p + normal * offset), colour, a);
		batch.add(ToScreen(p + normal * (offset - width / 2)), colour, 0);
	}
	for (size_t i = 0; i < n; i++) {
		const size_t j = (i + 1) % n;
		if (outline.reach[i] > shown || outline.reach[j] > shown)
			continue;
		const int a = first + static_cast<int>(i) * 3;
		const int b = first + static_cast<int>(j) * 3;
		batch.tri(a, a + 1, b);
		batch.tri(a + 1, b + 1, b);
		batch.tri(a + 1, a + 2, b + 1);
		batch.tri(a + 2, b + 2, b + 1);
	}
}

/** @brief Where flames rise off an outline: a point, the way out, how likely a flame starts there and how tall it burns. */
struct FlameSite {
	Vec pos;
	Vec out;
	float weight;
	float height;
};

/**
 * @brief Fire licking up off a line of sites: many small flamelets, each born on the line, rising and swaying with its
 * neighbours so they gather into tongues, white hot at the root and reddening as they thin out at the top.
 */
void DrawFire(const std::vector<FlameSite> &sites, int count, float scale, uint32_t seed, Rgb heart, Rgb body, Rgb tip, float strength, Batch &batch = Glowing)
{
	if (sites.empty() || strength <= 0)
		return;
	float total = 0;
	for (const FlameSite &site : sites)
		total += site.weight;
	const float t = AmbientTime;
	for (int i = 0; i < count; i++) {
		const uint32_t id = seed * 977U + static_cast<uint32_t>(i);
		const float life = 420 + 380 * Hash01(id, 1);
		const float clock = (t + Hash01(id, 2) * life) / life;
		const auto cycle = static_cast<uint32_t>(clock);
		const float a = clock - static_cast<float>(cycle);
		// Pick where this flamelet is born this time round, weighted toward the top.
		float pick = Hash01(id, cycle * 4 + 5) * total;
		size_t s = 0;
		while (s + 1 < sites.size() && pick > sites[s].weight) {
			pick -= sites[s].weight;
			s++;
		}
		const FlameSite &site = sites[s];
		const FlameSite &next = sites[(s + 1) % sites.size()];
		const float between = Hash01(id, cycle * 4 + 6);
		const Vec root = site.pos + (next.pos - site.pos) * between;
		Vec dir = site.out * 0.55F + Vec { 0, -1 };
		dir = dir * (1 / Length(dir));
		// Columns of fire swell and die down slowly, so the top breaks into separate tongues of different heights.
		const auto column = static_cast<uint32_t>(static_cast<int>(root.x / (2.5F * scale)) + 4096);
		const float swell = 0.45F + 1.05F * SmoothNoise(seed * 53U + column, t * 0.0028F);
		const float height = (17 + 22 * Hash01(id, cycle * 4 + 7)) * scale * site.height * swell;
		const float rise = std::pow(a, 1.15F);
		// Neighbouring flamelets sway together, so they read as tongues rather than sparks.
		const float sway = (SmoothNoise(seed * 31U + column, t * 0.006F - a * 2.2F) - 0.5F) * 12 * scale * a;
		const Vec pos = root + site.out * (0.6F * scale) + dir * (height * rise) + Vec { sway, 0 };
		const float size = (1.9F + 1.2F * Hash01(id, 3)) * scale * (1 - a * 0.7F) * std::min(1.F, 0.45F + a * 6);
		Rgb colour;
		if (a < 0.22F)
			colour = Mix(heart, body, a / 0.22F);
		else if (a < 0.6F)
			colour = Mix(body, tip, (a - 0.22F) / 0.38F);
		else
			colour = tip;
		const float alpha = 0.36F * strength * std::pow(1 - a, 1.3F) * std::min(1.F, a / 0.06F);
		SoftBlob(batch, pos, size * 0.85F, size * 2.1F, colour, alpha);
	}
}

/** @brief One line of the circle: glowing, white-hot just before the burning edge reaches it, then a fading scorch mark. */
void RitualLine(const RitualFx &fx, Vec a, Vec b, float width, Rgb colour, float alpha)
{
	const Colours &c = fx.colours;
	const int pieces = std::max(1, static_cast<int>(Length(b - a) / 10));
	for (int i = 0; i < pieces; i++) {
		const Vec p0 = a + (b - a) * (static_cast<float>(i) / pieces);
		const Vec p1 = a + (b - a) * (static_cast<float>(i + 1) / pieces);
		const float since = fx.age - (RitualBurnStart + RitualSide((p0 + p1) * 0.5F) * RitualBurnMs);
		const Vec w0 = RitualToWorld(fx, p0);
		const Vec w1 = RitualToWorld(fx, p1);
		if (since > 0) {
			const float scorch = 0.75F * (1 - since / RitualScorchMs);
			if (scorch > 0)
				SoftLine(GroundDark, w0, w1, width * 2.2F, { 22, 12, 8 }, { 22, 12, 8 }, scorch, scorch);
			const float embers = 1 - since / 160;
			if (embers > 0) {
				SoftLine(Ground, w0, w1, width * 1.6F, c.mid, c.edge, embers * alpha, embers * alpha);
				if (NextRandom() % 100 < static_cast<uint32_t>(10 * Intensity()) && !FloorHidden(w0)) {
					Particle p;
					p.pos = w0;
					p.vel = { Random(-14, 14), Random(-6, 6) };
					p.vz = Random(40, 120);
					p.gravity = -30;
					p.life = Random(400, 900);
					p.size0 = 2.2F;
					p.size1 = 0.3F;
					p.c0 = c.core;
					p.c1 = c.edge;
					AddParticle(p);
				}
			}
			continue;
		}
		// White-hot as the burning edge comes near.
		const float heat = std::clamp(1 + since / 110, 0.F, 1.F);
		SoftLine(Ground, w0, w1, width * (1 + heat), heat > 0.5F ? c.core : colour, heat > 0.5F ? c.core : colour, alpha, alpha);
		SoftLine(Ground, w0, w1, width * 4, colour, colour, alpha * (0.22F + 0.3F * heat), alpha * (0.22F + 0.3F * heat));
	}
}

/** @brief The bright tip of whatever is drawing the circle's lines, throwing a spark now and then. */
void RitualPen(const RitualFx &fx, Vec g, float size)
{
	const Vec w = RitualToWorld(fx, g);
	SoftDisc(Ground, w, size * 3, fx.colours.mid, 0.6F, true);
	SoftDisc(Ground, w, size, fx.colours.core, 1, false);
	if (NextRandom() % 100 < static_cast<uint32_t>(30 * Intensity()) && !FloorHidden(w)) {
		Particle p;
		p.pos = w;
		p.vel = { Random(-60, 60), Random(-30, 30) };
		p.vz = Random(40, 140);
		p.gravity = 260;
		p.life = Random(200, 450);
		p.size0 = 1.8F;
		p.size1 = 0.3F;
		p.c0 = fx.colours.core;
		p.c1 = fx.colours.mid;
		p.shape = Shape::Streak;
		AddParticle(p);
	}
}

/** @brief A ring of the circle, drawn in from the front round both sides to the back as shown goes from 0 to 1. */
void RitualRing(const RitualFx &fx, float radius, float shown, float width, Rgb colour, float alpha, bool pen)
{
	if (shown <= 0)
		return;
	const int segments = 72;
	for (int i = 0; i < segments; i++) {
		const float a0 = Pi / 2 + 2 * Pi * i / segments;
		const float a1 = Pi / 2 + 2 * Pi * (i + 1) / segments;
		const Vec p0 = RitualPoint(radius, a0);
		const Vec p1 = RitualPoint(radius, a1);
		if (RitualSide((p0 + p1) * 0.5F) <= shown)
			RitualLine(fx, p0, p1, width, colour, alpha);
	}
	if (pen && shown < 1) {
		RitualPen(fx, RitualPoint(radius, Pi / 2 + shown * Pi), width);
		RitualPen(fx, RitualPoint(radius, Pi / 2 - shown * Pi), width);
	}
}

/** @brief A polyline drawn up to a share of its length (0 to 1), with the pen at its end while it's being drawn. */
void RitualWrite(const RitualFx &fx, const std::vector<Polyline> &lines, float progress, float width, Rgb colour, float alpha)
{
	float total = 0;
	for (const Polyline &line : lines) {
		for (size_t i = 1; i < line.size(); i++)
			total += Length(line[i] - line[i - 1]);
	}
	float left = total * std::clamp(progress, 0.F, 1.F);
	for (const Polyline &line : lines) {
		for (size_t i = 1; i < line.size(); i++) {
			if (left <= 0)
				return;
			const float length = Length(line[i] - line[i - 1]);
			if (left >= length) {
				RitualLine(fx, line[i - 1], line[i], width, colour, alpha);
				left -= length;
				continue;
			}
			const Vec end = line[i - 1] + (line[i] - line[i - 1]) * (left / length);
			RitualLine(fx, line[i - 1], end, width, colour, alpha);
			if (progress < 1)
				RitualPen(fx, end, width * 0.8F);
			return;
		}
	}
}

/** @brief How many cracks hellfire breaks through the Horadric seal, when the first opens and how far apart they come. */
constexpr int SealCracks = 7;
constexpr float SealCrackStart = 1350;
constexpr float SealCrackSpread = 480;
constexpr float SealCrackGrowMs = 220;
/** @brief How long the fire takes to run round the band from a crack to the next one, in ms. */
constexpr float SealFireSpreadMs = 650;

/** @brief Where crack k of a ritual's seal crosses the band, and when it opens. */
float SealCrackAngle(const RitualFx &fx, int k)
{
	uint32_t seed = fx.seed * 2654435761U + static_cast<uint32_t>(k) * 97U + 1;
	return Pi / 2 + 2 * Pi * (static_cast<float>(k) + 0.5F) / SealCracks + (SeededRandom(seed) - 0.5F) * 0.5F;
}

float SealCrackTime(float angle)
{
	return SealCrackStart + RitualSide(RitualPoint(1, angle)) * SealCrackSpread;
}

/** @brief A crack across the band in ground space: a jagged line from the inner edge to the outer one, and a branch along it. */
std::array<Polyline, 2> SealCrack(const RitualFx &fx, int k, float inner, float outer)
{
	uint32_t seed = fx.seed * 40503U + static_cast<uint32_t>(k) * 7919U + 3;
	const float angle = SealCrackAngle(fx, k);
	std::array<Polyline, 2> lines;
	constexpr int Steps = 5;
	for (int i = 0; i <= Steps; i++) {
		const float f = static_cast<float>(i) / Steps;
		const float a = angle + (SeededRandom(seed) - 0.5F) * 0.07F;
		lines[0].push_back(RitualPoint(inner - 3 + (outer - inner + 6) * f, a));
	}
	const Vec middle = lines[0][Steps / 2];
	float a = std::atan2(middle.y, middle.x);
	float rad = Length(middle);
	const float way = SeededRandom(seed) < 0.5F ? -1.F : 1.F;
	lines[1].push_back(middle);
	for (int i = 0; i < 4; i++) {
		a += way * (0.04F + SeededRandom(seed) * 0.04F);
		rad = std::clamp(rad + (SeededRandom(seed) - 0.5F) * (outer - inner) * 0.5F, inner + 2, outer - 2);
		lines[1].push_back(RitualPoint(rad, a));
	}
	return lines;
}

/** @brief A small mark carved into the seal, strokes on a 3x3 grid like the Horadrim's script, in ground space. */
std::vector<Polyline> SealMark(uint32_t seed, Vec centre, Vec along, Vec across, float size)
{
	std::vector<Polyline> lines;
	const int strokes = 3 + static_cast<int>(SeededRandom(seed) * 2.99F);
	auto grid = [&]() { return static_cast<float>(static_cast<int>(SeededRandom(seed) * 2.99F)) - 1.F; };
	float u = grid();
	float v = -1;
	Polyline line { centre + along * (u * size) + across * (v * size) };
	for (int i = 0; i < strokes; i++) {
		const float nu = grid();
		const float nv = grid();
		if (nu == u && nv == v)
			continue;
		u = nu;
		v = nv;
		line.push_back(centre + along * (u * size) + across * (v * size));
	}
	lines.push_back(line);
	// A short bar across most marks, as the Horadric glyphs have.
	if (SeededRandom(seed) < 0.6F)
		lines.push_back({ centre + along * (-0.6F * size) + across * (0.25F * size), centre + along * (0.6F * size) + across * (0.25F * size) });
	return lines;
}

/**
 * @brief The outer band of the level-up circle: a plain stone ring carved with Horadric marks, like the seals the Horadrim
 * set over Diablo. It is laid from the front round both sides, its marks lit pale blue as it holds; then hellfire cracks it
 * open from inside, bursts up through each crack and runs round the band until the whole ring burns, and the burn takes it.
 */
void DrawHoradricSeal(RitualFx &fx, float laid)
{
	const Colours &c = fx.colours;
	const float r = fx.radius;
	const float age = fx.age;
	const float inner = r * 0.94F;
	const float outer = r * 1.1F;
	const float middle = (inner + outer) / 2;
	const Rgb stone { 52, 48, 46 };
	const Rgb rim { 112, 104, 96 };
	const Rgb groove { 12, 10, 10 };
	const Rgb horadric { 150, 185, 255 };

	std::array<float, SealCracks> crackAngle;
	std::array<float, SealCracks> crackTime;
	for (int k = 0; k < SealCracks; k++) {
		crackAngle[k] = SealCrackAngle(fx, k);
		crackTime[k] = SealCrackTime(crackAngle[k]);
	}
	const auto burnSince = [&](Vec g) { return age - (RitualBurnStart + RitualSide(g) * RitualBurnMs); };
	// How long a point of the band has been burning: fire spreads both ways from each crack once it opens.
	const auto burning = [&](float angle) {
		float best = -1;
		for (int k = 0; k < SealCracks; k++) {
			float d = std::abs(angle - crackAngle[k]);
			d = std::min(d, 2 * Pi - std::fmod(d, 2 * Pi));
			const float reached = crackTime[k] + SealCrackGrowMs * 0.6F + d / (2 * Pi / SealCracks) * SealFireSpreadMs;
			best = std::max(best, age - reached);
		}
		return best;
	};

	// The stone band, laid round from the front, crumbling away as the burn goes past.
	constexpr int Segments = 96;
	const int band = static_cast<int>(GroundDark.vertices.size());
	for (int i = 0; i <= Segments; i++) {
		const float a = Pi / 2 + 2 * Pi * i / Segments;
		GroundDark.add(ToScreen(RitualToWorld(fx, RitualPoint(inner, a))), stone, 0);
		GroundDark.add(ToScreen(RitualToWorld(fx, RitualPoint(middle, a))), stone, 0);
		GroundDark.add(ToScreen(RitualToWorld(fx, RitualPoint(outer, a))), stone, 0);
	}
	for (int i = 0; i < Segments; i++) {
		const float a = Pi / 2 + 2 * Pi * (i + 0.5F) / Segments;
		const Vec g = RitualPoint(middle, a);
		if (RitualSide(g) > laid)
			continue;
		const float crumble = std::clamp(burnSince(g) / 500, 0.F, 1.F);
		const float alpha = 0.88F * (1 - crumble);
		for (int v = 0; v < 3; v++) {
			GroundDark.vertices[band + i * 3 + v].color.a = static_cast<uint8_t>(alpha * (v == 1 ? 255 : 200));
			GroundDark.vertices[band + (i + 1) * 3 + v].color.a = static_cast<uint8_t>(alpha * (v == 1 ? 255 : 200));
		}
		const int p = band + i * 3;
		const int q = band + (i + 1) * 3;
		GroundDark.tri(p, p + 1, q);
		GroundDark.tri(p + 1, q + 1, q);
		GroundDark.tri(p + 1, p + 2, q + 1);
		GroundDark.tri(p + 2, q + 2, q + 1);
		// Its carved edges.
		const float a0 = Pi / 2 + 2 * Pi * i / Segments;
		const float a1 = Pi / 2 + 2 * Pi * (i + 1) / Segments;
		for (const float edge : { inner, outer }) {
			const Vec w0 = RitualToWorld(fx, RitualPoint(edge, a0));
			const Vec w1 = RitualToWorld(fx, RitualPoint(edge, a1));
			SoftLine(GroundDark, w0, w1, 2.2F, rim, rim, 0.75F * (1 - crumble), 0.75F * (1 - crumble));
		}
	}

	// Horadric marks cut round it, lit pale blue while the seal holds, turning to embers as the fire takes them.
	constexpr int Marks = 22;
	for (int m = 0; m < Marks; m++) {
		const float a = Pi / 2 + 2 * Pi * (m + 0.5F) / Marks;
		const Vec g = RitualPoint(middle, a);
		if (RitualSide(g) > laid)
			continue;
		const float crumble = std::clamp(burnSince(g) / 400, 0.F, 1.F);
		if (crumble >= 1)
			continue;
		const Vec across = RitualPoint(1, a);
		const Vec along { -across.y, across.x };
		const float lit = burning(a);
		const float hold = std::clamp((age - RitualSide(g) * RitualRingMs) / 250, 0.F, 1.F) * (lit > 0 ? std::max(0.F, 1 - lit / 250) : 1.F);
		const float heat = lit > 0 ? std::min(1.F, lit / 250) : 0.F;
		for (const Polyline &line : SealMark(fx.seed + static_cast<uint32_t>(m) * 131U, g, along, across, (outer - inner) * 0.24F)) {
			for (size_t s = 0; s + 1 < line.size(); s++) {
				const Vec w0 = RitualToWorld(fx, line[s]);
				const Vec w1 = RitualToWorld(fx, line[s + 1]);
				SoftLine(GroundDark, w0, w1, 2.4F, groove, groove, 0.8F * (1 - crumble), 0.8F * (1 - crumble));
				if (hold > 0)
					SoftLine(Ground, w0, w1, 2.2F, horadric, horadric, 0.45F * hold, 0.45F * hold);
				if (heat > 0)
					SoftLine(Ground, w0, w1, 2, c.mid, c.core, 0.6F * heat * (1 - crumble), 0.6F * heat * (1 - crumble));
			}
		}
	}

	// The cracks: black splits in the stone with hellfire glaring up through them, growing as they open.
	std::vector<FlameSite> back;
	std::vector<FlameSite> front;
	for (int k = 0; k < SealCracks; k++) {
		const float open = (age - crackTime[k]) / SealCrackGrowMs;
		if (open <= 0)
			continue;
		const float crumble = std::clamp(burnSince(RitualPoint(middle, crackAngle[k])) / 500, 0.F, 1.F);
		const float fade = 1 - crumble;
		const float flash = std::clamp(1 - (open - 1) / 2.5F, 0.F, 1.F);
		const std::array<Polyline, 2> crack = SealCrack(fx, k, inner, outer);
		for (int l = 0; l < 2; l++) {
			const Polyline &line = crack[l];
			const float shown = std::clamp(l == 0 ? open : open * 1.6F - 0.6F, 0.F, 1.F) * static_cast<float>(line.size() - 1);
			for (size_t s = 0; s + 1 < line.size() && static_cast<float>(s) < shown; s++) {
				const float f = std::min(1.F, shown - static_cast<float>(s));
				const Vec w0 = RitualToWorld(fx, line[s]);
				const Vec w1 = RitualToWorld(fx, line[s] + (line[s + 1] - line[s]) * f);
				const float width = l == 0 ? 3.2F : 2.2F;
				SoftLine(GroundDark, w0, w1, width * 1.8F, groove, groove, 0.9F * fade, 0.9F * fade);
				SoftLine(Ground, w0, w1, width * 4, c.edge, c.edge, (0.3F + 0.4F * flash) * fade, (0.3F + 0.4F * flash) * fade);
				SoftLine(Ground, w0, w1, width, c.mid, c.core, (0.8F + 0.2F * flash) * fade, (0.8F + 0.2F * flash) * fade);
			}
		}
		const Vec at = RitualToWorld(fx, RitualPoint(Random(inner, outer), crackAngle[k] + Random(-0.04F, 0.04F)));
		if (open < 1.3F && NextRandom() % 100 < static_cast<uint32_t>(60 * Intensity()) && !FloorHidden(at)) {
			// Chips of stone and sparks thrown up as it splits.
			Spray(at, 1, 20, 70, 400, 700, Shape::Chunk, { 90, 84, 78 }, { 40, 36, 34 }, 2.2F, 1.6F, 120, 260, 700, 0.4F, 1);
			Spray(at, 2, 10, 50, 300, 600, Shape::Streak, c.core, c.edge, 2.2F, 0.4F, 60, 160, -20, 0.5F, 1);
		}
	}

	// Fire on the band: up through each crack first, then running round until the whole ring burns, dying where the
	// burn has gone past. Flames at the back hide behind whoever stands in front of them.
	constexpr int Sites = 120;
	for (int i = 0; i < Sites; i++) {
		const float a = Pi / 2 + 2 * Pi * (i + 0.5F) / Sites;
		const float lit = burning(a);
		if (lit <= 0)
			continue;
		const Vec g = RitualPoint(middle, a);
		const float since = burnSince(g);
		const float life = std::min(1.F, lit / 200) * (since > 0 ? std::max(0.F, 1 - since / 350) : 1.F);
		if (life <= 0)
			continue;
		// Taller where a crack has just burst.
		float burst = 0;
		for (int k = 0; k < SealCracks; k++) {
			float d = std::abs(a - crackAngle[k]);
			d = std::min(d, 2 * Pi - std::fmod(d, 2 * Pi));
			const float near = std::max(0.F, 1 - d / 0.25F);
			const float fresh = std::clamp(1 - (age - crackTime[k] - SealCrackGrowMs) / 900, 0.F, 1.F);
			burst = std::max(burst, near * fresh);
		}
		// Flames at the back, or rising from behind someone or something standing on the ring, go behind them.
		const FlameSite site { RitualToWorld(fx, g), { 0, 0 }, life, (0.7F + 1.1F * burst) * life };
		(std::sin(a) < 0 || FloorHidden(site.pos) ? back : front).push_back(site);
	}
	DrawFire(back, 300, 1.7F, fx.seed, { 255, 235, 160 }, c.mid, c.edge, 1.2F, Ground);
	DrawFire(front, 300, 1.7F, fx.seed + 1, { 255, 235, 160 }, c.mid, c.edge, 1.2F, Glowing);
}

void DrawRituals()
{
	for (RitualFx &fx : Rituals) {
		const Colours &c = fx.colours;
		const float r = fx.radius;
		const float age = fx.age;
		const float pulse = 0.85F + 0.15F * std::sin(age * 0.009F);
		const float burnt = std::clamp((age - RitualBurnStart) / RitualBurnMs, 0.F, 1.F);

		// The floor inside the circle glows red until the burn has gone round it.
		SoftDisc(Ground, fx.pos, r, c.edge, 0.22F * EaseOut(age / 600) * (1 - burnt), true);

		// The outer band: a Horadric seal laid round from the front, with a thin line of hellfire just inside it.
		const float ring = EaseOut(age / RitualRingMs);
		DrawHoradricSeal(fx, ring);
		RitualRing(fx, r * 0.92F, ring, 1.4F, c.mid, 0.8F * pulse, true);

		// The pentagram, one line after another, its lower point to the front: P0, P2, P4, P1, P3 and back to P0.
		std::array<Vec, 5> star;
		for (int k = 0; k < 5; k++)
			star[k] = RitualPoint(r * 0.66F, Pi / 2 + 2 * Pi * k / 5);
		for (int j = 0; j < 5; j++) {
			const float drawn = (age - RitualStarStart - j * RitualStrokeMs) / RitualStrokeMs;
			if (drawn <= 0)
				break;
			const std::vector<Polyline> stroke { { star[(2 * j) % 5], star[(2 * j + 2) % 5] } };
			RitualWrite(fx, stroke, drawn, 2.4F, c.mid, pulse);
		}
		// Then the inner double ring that holds it.
		const float inner = EaseOut((age - RitualInnerStart) / RitualInnerMs);
		RitualRing(fx, r * 0.69F, inner, 2, c.mid, pulse, true);
		RitualRing(fx, r * 0.66F, inner, 1.2F, c.core, 0.7F * pulse, false);

		// The runes, written one by one round the band from the front, each flaring as it's finished.
		const float height = r * 0.17F;
		const float width = r * 0.13F;
		for (int k = 0; k < RitualRunes; k++) {
			const float written = (age - RitualRuneStart - k * RitualRuneMs) / RitualRuneMs;
			if (written <= 0)
				break;
			const float angle = Pi / 2 + (k + 0.5F) * 2 * Pi / RitualRunes;
			const Vec out = RitualPoint(1, angle);
			// Their tops face the middle, so the ones at the front read upright.
			const Vec right { out.y, -out.x };
			const Vec centre = RitualPoint(r * 0.815F, angle);
			std::vector<Polyline> lines = RuneStrokes(fx.runes[k]);
			for (Polyline &line : lines) {
				for (Vec &v : line)
					v = centre + right * ((v.x - 0.5F) * width) + out * ((v.y - 0.5F) * height);
			}
			const float flare = std::clamp(1 - (age - RitualRuneStart - (k + 1) * RitualRuneMs) / 350, 0.F, 1.F);
			RitualWrite(fx, lines, written, 2 + flare, flare > 0.5F ? c.core : c.mid, std::min(1.F, pulse + flare));
		}

	}
}

/** @brief A fully saturated colour around the colour wheel (0 to 1). */
Rgb Hue(float h)
{
	h = (h - std::floor(h)) * 6;
	const float x = 1 - std::abs(std::fmod(h, 2.F) - 1);
	const auto c = [](float v) { return static_cast<uint8_t>(v * 255); };
	switch (static_cast<int>(h)) {
	case 0: return { 255, c(x), 0 };
	case 1: return { c(x), 255, 0 };
	case 2: return { 0, 255, c(x) };
	case 3: return { 0, c(x), 255 };
	case 4: return { c(x), 0, 255 };
	default: return { 255, 0, c(x) };
	}
}

/** @brief An oval ring facing the camera, with soft edges. */
void SoftOval(Batch &batch, Vec centre, float rx, float ry, float width, Rgb colour, float alpha, float wobble = 0, uint32_t seed = 1)
{
	const Vec c = ToScreen(centre);
	rx *= CameraScale;
	ry *= CameraScale;
	width *= CameraScale;
	if (rx < 0.5F || ry < 0.5F)
		return;
	const int segments = 48;
	const int first = static_cast<int>(batch.vertices.size());
	for (int i = 0; i < segments; i++) {
		const float angle = 2 * Pi * i / segments;
		const float k = 1 + (wobble > 0 ? (SeededRandom(seed) - 0.5F) * 2 * wobble : 0);
		const Vec dir { std::cos(angle), std::sin(angle) };
		const Vec on { dir.x * rx * k, dir.y * ry * k };
		const Vec out { dir.x * width / 2, dir.y * width / 2 };
		batch.add(c + on + out, colour, 0);
		batch.add(c + on, colour, alpha);
		batch.add(c + on - out, colour, 0);
	}
	for (int i = 0; i < segments; i++) {
		const int a = first + i * 3;
		const int b = first + ((i + 1) % segments) * 3;
		batch.tri(a, a + 1, b);
		batch.tri(a + 1, b + 1, b);
		batch.tri(a + 1, a + 2, b + 1);
		batch.tri(a + 2, b + 2, b + 1);
	}
}

/** @brief A soft oval facing the camera, bright in the middle and fading to its edge. */
void SoftOvalDisc(Batch &batch, Vec centre, float rx, float ry, Rgb colour, float alpha, float edgeAlpha = 0)
{
	const Vec c = ToScreen(centre);
	rx *= CameraScale;
	ry *= CameraScale;
	if (rx < 0.3F || ry < 0.3F)
		return;
	const int segments = 36;
	const int middle = batch.add(c, colour, alpha);
	const int first = static_cast<int>(batch.vertices.size());
	for (int i = 0; i < segments; i++) {
		const float angle = 2 * Pi * i / segments;
		batch.add(c + Vec { std::cos(angle) * rx, std::sin(angle) * ry }, colour, edgeAlpha);
	}
	for (int i = 0; i < segments; i++)
		batch.tri(middle, first + i, first + (i + 1) % segments);
}

/**
 * @brief The shadow of whatever passes under the Hell crack (CrackShadow), dark on the floor along it as it goes: the
 * glow it hides dims by itself, and this darkens the red the crack's own art is painted with.
 */
void DrawCrackShadow()
{
	const HellCrackState &crack = HellCrack;
	if (leveltype != DTYPE_TOWN || !crack.found || crack.shadowFrom < 0 || atmosphere::Strength(atmosphere::Knob::HellCrack) <= 0)
		return;
	const float t = (AmbientTime - crack.shadowFrom) / crack.shadowMs;
	if (t < 0 || t > 1)
		return;
	const float eased = t + 0.08F * std::sin(2 * Pi * t);
	const float reach = crack.half + 40;
	const float at = crack.shadowWay * (-reach + 2 * reach * eased);
	// Only over the crack itself: it fades in and out as it reaches the crack's ends.
	const float over = std::clamp((crack.half + 10 - std::abs(at)) / 30.F, 0.F, 1.F);
	if (over <= 0)
		return;
	const Vec centre = crack.middle + crack.way * at;
	SoftOvalDisc(GroundDark, centre, 30, 13, { 4, 0, 0 }, 0.55F * over);
	SoftOvalDisc(GroundDark, centre, 16, 7, { 4, 0, 0 }, 0.35F * over);
}

/**
 * @brief The swirl: a smooth sheet of light turning into the eye, like the classic portal's bands but without a line
 * in it. A polar mesh whose vertices are lit by two soft spiral waves, so the light flows inward as it turns.
 */
void PortalVortex(Vec centre, float rx, float ry, float spin, const Colours &c, float alpha, float pull)
{
	constexpr int Rings = 22;
	constexpr int Segments = 40;
	const Vec screen = ToScreen(centre);
	rx *= CameraScale;
	ry *= CameraScale;
	const int first = static_cast<int>(Glowing.vertices.size());
	for (int i = 0; i <= Rings; i++) {
		const float rho = static_cast<float>(i) / Rings;
		for (int j = 0; j < Segments; j++) {
			const float theta = 2 * Pi * j / Segments;
			// Two bands winding in, and a fainter third one turning the other way deeper in.
			const float wave = 0.5F + 0.5F * std::cos(2 * theta - 7.5F * rho + spin * 2);
			const float under = 0.5F + 0.5F * std::cos(3 * theta + 5 * rho - spin * 1.3F);
			float light = wave * wave * (0.75F + 0.25F * under) + 0.12F * under;
			// Bright toward the rim and at the eye, darker in the throat between them.
			const float depth = 0.35F + 0.65F * std::pow(rho, 1.5F) + 0.55F * std::pow(1 - rho, 6);
			light *= depth;
			const Rgb colour = Mix(Mix(c.edge, c.mid, std::min(light * 1.6F, 1.F)), c.core, std::max(0.F, light - 0.55F) * 1.8F);
			const float a = std::clamp(light * (0.9F + 0.4F * pull), 0.F, 1.F) * alpha;
			Glowing.add(screen + Vec { std::cos(theta) * rx * rho, std::sin(theta) * ry * rho }, colour, a);
		}
	}
	for (int i = 0; i < Rings; i++) {
		for (int j = 0; j < Segments; j++) {
			const int a0 = first + i * Segments + j;
			const int a1 = first + i * Segments + (j + 1) % Segments;
			const int b0 = a0 + Segments;
			const int b1 = a1 + Segments;
			Glowing.tri(a0, b0, b1);
			Glowing.tri(a0, b1, a1);
		}
	}
}

/** @brief Thin rays of light standing up from the seal's rim into the sky. */
void PortalRays(Vec pos, float radius, int count, float height, const Colours &c, float alpha, float spin)
{
	for (int i = 0; i < count; i++) {
		const float a = spin + 2 * Pi * i / count;
		const Vec foot = OnGround(pos, radius, a);
		const float h = height * (0.7F + 0.3F * std::sin(a * 3 + AmbientTime * 0.004F));
		SoftLine(Glowing, foot, foot - Vec { 0, h }, 2.5F, c.core, c.mid, 0.8F * alpha, 0);
		SoftLine(Glowing, foot, foot - Vec { 0, h * 0.8F }, 9, c.mid, c.edge, 0.25F * alpha, 0);
	}
}

/** @brief A point of a seal drawn on the ground: unit coordinates (x right, y away from the camera) to the world. */
Vec SealPoint(Vec pos, float radius, float u, float v)
{
	return pos + Vec { u * radius, v * radius * 0.5F };
}

/**
 * @brief Lines of a seal drawn in one after another: @p laid is how much of the whole is written, 0 to 1, with a bright
 * pen point at the end of the line being written.
 */
void SealStrokes(Vec pos, float radius, const std::vector<Polyline> &strokes, float laid, float width, const Colours &c, float alpha)
{
	float total = 0;
	for (const Polyline &line : strokes)
		for (size_t k = 1; k < line.size(); k++)
			total += Length(line[k] - line[k - 1]);
	float budget = laid * total;
	for (const Polyline &line : strokes) {
		for (size_t k = 1; k < line.size(); k++) {
			const float len = Length(line[k] - line[k - 1]);
			if (budget <= 0)
				return;
			const float part = std::min(1.F, budget / len);
			const Vec a = line[k - 1];
			const Vec b = a + (line[k] - a) * part;
			const Vec pa = SealPoint(pos, radius, a.x, a.y);
			const Vec pb = SealPoint(pos, radius, b.x, b.y);
			SoftLine(Ground, pa, pb, width, c.mid, c.mid, 0.95F * alpha, 0.95F * alpha);
			SoftLine(Ground, pa, pb, width * 4, c.mid, c.mid, 0.22F * alpha, 0.22F * alpha);
			SoftLine(Ground, pa, pb, width * 0.45F, c.core, c.core, 0.8F * alpha, 0.8F * alpha);
			if (part < 1) {
				SoftDisc(Ground, pb, 7, c.core, alpha, true);
				return;
			}
			budget -= len;
		}
	}
}

/** @brief The Horadric symbol: a spiked triangle round a gem, two blades and two drips. */
const std::vector<Polyline> &HoradricSymbol()
{
	static const std::vector<Polyline> strokes = [] {
		std::vector<Polyline> lines;
		auto add = [&](std::initializer_list<Vec> points) { lines.emplace_back(points); };
		// The triangle, doubled like the engraving, with a diamond spike on each corner.
		add({ { 0, -0.98F }, { 0.92F, 0.72F }, { -0.92F, 0.72F }, { 0, -0.98F } });
		add({ { 0, -0.8F }, { 0.78F, 0.63F }, { -0.78F, 0.63F }, { 0, -0.8F } });
		add({ { 0, -1.2F }, { 0.1F, -0.98F }, { 0, -0.76F }, { -0.1F, -0.98F }, { 0, -1.2F } });
		add({ { -1.12F, 0.8F }, { -0.92F, 0.58F }, { -0.74F, 0.72F }, { -0.92F, 0.9F }, { -1.12F, 0.8F } });
		add({ { 1.12F, 0.8F }, { 0.92F, 0.58F }, { 0.74F, 0.72F }, { 0.92F, 0.9F }, { 1.12F, 0.8F } });
		// The gem.
		add({ { 0, -0.6F }, { 0.18F, -0.28F }, { 0, 0.02F }, { -0.18F, -0.28F }, { 0, -0.6F } });
		add({ { 0, -0.6F }, { 0, 0.02F } });
		add({ { -0.18F, -0.28F }, { 0.18F, -0.28F } });
		// The blades either side, and the point between them.
		add({ { -0.52F, 0.1F }, { -0.36F, 0.04F }, { -0.14F, 0.1F }, { -0.07F, 0.2F }, { -0.2F, 0.23F }, { -0.44F, 0.2F }, { -0.52F, 0.1F } });
		add({ { 0.52F, 0.1F }, { 0.36F, 0.04F }, { 0.14F, 0.1F }, { 0.07F, 0.2F }, { 0.2F, 0.23F }, { 0.44F, 0.2F }, { 0.52F, 0.1F } });
		add({ { 0, 0.26F }, { 0.04F, 0.34F }, { -0.04F, 0.34F }, { 0, 0.26F } });
		// The drips.
		add({ { -0.5F, 0.3F }, { -0.28F, 0.3F }, { -0.3F, 0.42F }, { -0.36F, 0.5F }, { -0.3F, 0.6F }, { -0.34F, 0.64F }, { -0.38F, 0.58F } });
		add({ { 0.5F, 0.3F }, { 0.28F, 0.3F }, { 0.3F, 0.42F }, { 0.36F, 0.5F }, { 0.3F, 0.6F }, { 0.34F, 0.64F }, { 0.38F, 0.58F } });
		return lines;
	}();
	return strokes;
}

/** @brief The Horadrim circle: two rings, a star of two triangles, three small circled triangles and cross marks. */
const std::vector<Polyline> &HoradrimCircle()
{
	static const std::vector<Polyline> strokes = [] {
		std::vector<Polyline> lines;
		auto ring = [&](float r, int n, float from = 0, float to = 2 * Pi) {
			Polyline line;
			for (int i = 0; i <= n; i++) {
				const float a = from + (to - from) * i / n;
				line.push_back({ std::cos(a) * r, std::sin(a) * r });
			}
			lines.push_back(line);
		};
		auto triangle = [&](float r, float start, Vec at = { 0, 0 }) {
			Polyline line;
			for (int i = 0; i <= 3; i++) {
				const float a = start + 2 * Pi * i / 3;
				line.push_back(at + Vec { std::cos(a) * r, std::sin(a) * r });
			}
			lines.push_back(line);
		};
		ring(1.F, 72);
		ring(0.9F, 72);
		// The big triangle pointing away from the camera, and a fainter one against it.
		triangle(0.82F, Pi / 2);
		triangle(0.82F, -Pi / 2);
		ring(0.64F, 60);
		// Small circled triangles on the big triangle's corners.
		for (int i = 0; i < 3; i++) {
			const float a = Pi / 2 + 2 * Pi * i / 3;
			const Vec at { std::cos(a) * 0.82F, std::sin(a) * 0.82F };
			Polyline line;
			for (int k = 0; k <= 24; k++)
				line.push_back(at + Vec { std::cos(2 * Pi * k / 24) * 0.14F, std::sin(2 * Pi * k / 24) * 0.14F });
			lines.push_back(line);
			triangle(0.08F, a + Pi, at);
		}
		// Cross marks at the four quarters outside the rings.
		for (int i = 0; i < 4; i++) {
			const float a = Pi / 4 + Pi * i / 2;
			const Vec d { std::cos(a), std::sin(a) };
			const Vec n { -d.y, d.x };
			lines.push_back({ d * 1.02F, d * 1.14F });
			lines.push_back({ d * 1.1F - n * 0.05F, d * 1.1F + n * 0.05F });
		}
		return lines;
	}();
	return strokes;
}

/** @brief A line of the red portal's seal, with when in its burning (0 to 1) the fire catches at its start and reaches its end. */
struct BurnStroke {
	Polyline line;
	float from;
	float to;
};

/** @brief Where the red portal's star has its points, in the seal's unit coordinates: the lone point toward the camera. */
Vec InfernalTip(int k, float r)
{
	const float a = Pi / 2 + 2 * Pi * static_cast<float>(k) / 5;
	return { std::cos(a) * r, std::sin(a) * r };
}

/**
 * @brief The red portal's seal: a pentagram, its lone point toward the camera, inside a ring and a toothed ring, with
 * a thorn out of each point. The star catches first, along all five lines at once; the fire runs both ways round the
 * rings from its points, and the thorns flare last.
 */
const std::vector<BurnStroke> &InfernalSeal()
{
	static const std::vector<BurnStroke> strokes = [] {
		std::vector<BurnStroke> lines;
		for (int k = 0; k < 5; k++)
			lines.push_back({ { InfernalTip(k, 0.9F), InfernalTip(k + 2, 0.9F) }, 0.F, 0.36F });
		for (int k = 0; k < 5; k++) {
			const float a0 = Pi / 2 + 2 * Pi * static_cast<float>(k) / 5;
			for (const float way : { 1.F, -1.F }) {
				Polyline inner;
				for (int i = 0; i <= 12; i++) {
					const float a = a0 + way * (Pi / 5) * static_cast<float>(i) / 12;
					inner.push_back({ std::cos(a) * 0.9F, std::sin(a) * 0.9F });
				}
				Polyline teeth;
				for (int i = 0; i <= 8; i++) {
					const float a = a0 + way * (Pi / 5) * static_cast<float>(i) / 8;
					const float r = i % 2 == 1 ? 1.15F : 1.F;
					teeth.push_back({ std::cos(a) * r, std::sin(a) * r });
				}
				lines.push_back({ inner, 0.3F, 0.6F });
				lines.push_back({ teeth, 0.42F, 0.8F });
			}
		}
		for (int k = 0; k < 5; k++) {
			const float a = Pi / 2 + 2 * Pi * static_cast<float>(k) / 5;
			lines.push_back({ { { std::cos(a - 0.07F), std::sin(a - 0.07F) }, { std::cos(a) * 1.36F, std::sin(a) * 1.36F }, { std::cos(a + 0.07F), std::sin(a + 0.07F) } }, 0.66F, 0.86F });
		}
		return lines;
	}();
	return strokes;
}

/**
 * @brief The red portal's seal burnt into the floor as far as @p burn (0 to 1): a charred scorch under each line, white
 * hot where the fire has just reached and cooling to a crimson glow that swells with @p glow. The points the fire is
 * running along go in @p fronts.
 */
void BurnStrokes(Vec pos, float radius, float burn, float width, const Colours &c, float alpha, float glow, std::vector<Vec> &fronts)
{
	for (const BurnStroke &stroke : InfernalSeal()) {
		if (burn <= stroke.from)
			continue;
		const Polyline &line = stroke.line;
		float total = 0;
		for (size_t k = 1; k < line.size(); k++)
			total += Length(line[k] - line[k - 1]);
		const float span = stroke.to - stroke.from;
		const float reached = std::min(1.F, (burn - stroke.from) / span) * total;
		float walked = 0;
		for (size_t k = 1; k < line.size() && walked < reached; k++) {
			const Vec a = line[k - 1];
			const Vec b = line[k];
			const float len = Length(b - a);
			const int pieces = std::max(1, static_cast<int>(len * radius / 9));
			for (int i = 0; i < pieces; i++) {
				const float s0 = walked + len * static_cast<float>(i) / static_cast<float>(pieces);
				if (s0 >= reached)
					break;
				const float s1 = std::min(walked + len * static_cast<float>(i + 1) / static_cast<float>(pieces), reached);
				const Vec u0 = a + (b - a) * ((s0 - walked) / len);
				const Vec u1 = a + (b - a) * ((s1 - walked) / len);
				const Vec p0 = SealPoint(pos, radius, u0.x, u0.y);
				const Vec p1 = SealPoint(pos, radius, u1.x, u1.y);
				// How long ago, in the burning, the fire passed here: white hot at first, then cooling.
				const float since = burn - (stroke.from + span * s1 / total);
				const float heat = std::clamp(1 - since / 0.2F, 0.F, 1.F);
				const Rgb colour = Mix(Mix(c.mid, HellEmber, 0.35F + 0.65F * heat), HellFlame, heat * heat);
				const float bright = alpha * std::min(1.F, 0.6F + 0.35F * glow + 0.4F * heat);
				SoftLine(GroundDark, p0, p1, width * 2.8F, HellChar, HellChar, 0.8F * alpha, 0.8F * alpha);
				SoftLine(Ground, p0, p1, width, colour, colour, bright, bright);
				SoftLine(Ground, p0, p1, width * 4.5F, c.mid, c.mid, (0.16F + 0.12F * glow + 0.2F * heat) * alpha, (0.16F + 0.12F * glow + 0.2F * heat) * alpha);
				SoftLine(Ground, p0, p1, width * 0.4F, c.core, c.core, (0.3F + 0.7F * heat) * alpha, (0.3F + 0.7F * heat) * alpha);
				if (s1 >= reached && reached < total)
					fronts.push_back(p1);
			}
			walked += len;
		}
	}
}

/** @brief The seal under the portal: the Horadric symbol or the Horadrim circle, written into the floor as the portal is cast. */
void PortalSeal(const PortalFx &portal, const Colours &c, float laid, float alpha, float spin)
{
	const float r = PortalSealRadius;
	if (portal.style == 0) {
		SealStrokes(portal.pos, r * 1.15F, HoradricSymbol(), laid, 3.4F, c, alpha);
		return;
	}
	SealStrokes(portal.pos, r, HoradrimCircle(), laid, 2.6F, c, alpha);
	// Runes written round the band between the rings, turning slowly, once the rings are closed.
	if (laid < 0.3F)
		return;
	const float shown = std::min(1.F, (laid - 0.3F) / 0.7F);
	for (size_t i = 0; i < portal.runes.size(); i++) {
		if (shown * static_cast<float>(portal.runes.size()) < static_cast<float>(i) + 0.5F)
			break;
		const float a = spin + 2 * Pi * static_cast<float>(i) / static_cast<float>(portal.runes.size());
		const Vec at = OnGround(portal.pos, r * 0.74F, a);
		const Vec along { std::cos(a + Pi / 2), std::sin(a + Pi / 2) * 0.5F };
		const Vec across { -along.y * 2, along.x * 0.5F };
		const float k = r * 0.02F;
		for (const Polyline &line : RuneStrokes(portal.runes[i])) {
			for (size_t j = 1; j < line.size(); j++) {
				const Vec p0 = at + along * ((line[j - 1].x - 4) * k) + across * ((line[j - 1].y - 4) * k);
				const Vec p1 = at + along * ((line[j].x - 4) * k) + across * ((line[j].y - 4) * k);
				SoftLine(Ground, p0, p1, 1.6F, c.core, c.core, 0.9F * alpha, 0.9F * alpha);
				SoftLine(Ground, p0, p1, 5, c.mid, c.mid, 0.22F * alpha, 0.22F * alpha);
			}
		}
	}
}

/** @brief Motes orbiting the portal in the air, each with a short tail. */
void PortalOrbit(const PortalFx &portal, Vec centre, float rx, float ry, const Colours &c, float alpha)
{
	const float t = AmbientTime * 0.001F;
	for (int i = 0; i < 14; i++) {
		uint32_t seed = portal.seed + static_cast<uint32_t>(i) * 2654435761U;
		const float speed = 0.5F + SeededRandom(seed) * 0.6F;
		const float tilt = (SeededRandom(seed) - 0.5F) * 1.2F;
		const float reach = 1.25F + SeededRandom(seed) * 0.6F;
		const float phase = SeededRandom(seed) * 2 * Pi;
		const float lift = (SeededRandom(seed) - 0.5F) * ry * 1.2F;
		auto at = [&](float dt) {
			const float a = phase + (t - dt) * speed * (1 + portal.pull) * 2;
			const Vec flat { std::cos(a) * rx * reach * 1.6F, std::sin(a) * rx * reach * 0.55F };
			return centre + Vec { flat.x, flat.y * std::cos(tilt) + lift * std::sin(tilt) } + Vec { 0, lift * std::cos(tilt) * 0.5F };
		};
		// Behind the portal the mote is dimmer, as if passing through the dark.
		const float a = phase + t * speed * (1 + portal.pull) * 2;
		const float behind = std::sin(a) < 0 ? 0.45F : 1.F;
		const Vec head = at(0);
		SoftLine(Glowing, at(0.06F), head, 2.4F, c.edge, c.core, 0, 0.9F * alpha * behind);
		SoftDisc(Glowing, head, 2.6F, c.core, alpha * behind, false);
		SoftDisc(Glowing, head, 7, c.mid, 0.25F * alpha * behind, false);
	}
}

void DrawPortal(const PortalFx &portal)
{
	const Colours c = PortalColours(portal);
	const Vec centre = portal.pos - Vec { 0, PortalLift };
	const float t = AmbientTime;
	const float phase = static_cast<float>(portal.seed % 89);
	const float pull = portal.pull;
	// Casting: the seal is written, a seam of light rises, then the portal tears open with a spring.
	const float laid = EaseOut(portal.age / PortalSealMs);
	const float seam = EaseOut((portal.age - 260) / 300);
	float open = portal.age < PortalTearStart ? 0.F : EaseOutBack((portal.age - PortalTearStart) / (PortalOpenMs - PortalTearStart));
	float fade = 1;
	if (portal.closing >= 0) {
		const float shut = std::clamp(portal.closing / PortalCloseMs, 0.F, 1.F);
		open = 1 - shut * shut;
		fade = 1 - shut * 0.5F;
	}
	const float breath = 0.85F + 0.15F * std::sin(t * 0.0035F + phase) + 0.3F * pull;
	const float spin = t * (0.0024F + 0.003F * pull) + phase;

	// The seal on the floor, and the light the portal throws over it.
	const float sealAlpha = (portal.age >= PortalOpenMs ? 0.6F + 0.3F * pull : 1.F) * fade;
	PortalSeal(portal, c, laid, sealAlpha, spin * 0.3F);
	if (open > 0) {
		SoftDisc(Ground, portal.pos, PortalSealRadius * (1.1F + 0.3F * pull) * std::min(open, 1.F), c.mid, (0.2F + 0.12F * pull) * breath * fade, true);
		SoftDisc(Ground, portal.pos, TileRadius * 0.9F * open, c.core, 0.22F * breath * fade, true);
		SoftDisc(GroundDark, portal.pos, PortalSealRadius * 0.95F, { 2, 2, 12 }, 0.25F * fade, true);
	}
	// Rays standing up from the seal as it opens, and again when a hero arrives.
	const float raysAge = portal.arrived >= 0 && portal.arrived < PortalRaysMs ? portal.arrived : portal.age - PortalTearStart;
	if (raysAge >= 0 && raysAge < PortalRaysMs && portal.closing < 0) {
		const float k = raysAge / PortalRaysMs;
		PortalRays(portal.pos, PortalSealRadius * (1 + 0.2F * k), 16, 135 * EaseOut(k * 3) * (1 - k * k), c, 1 - k, spin * 0.3F);
	}

	// The seam: a line of light standing on the tile, with lightning crawling up it, which the portal opens out from.
	if (seam > 0 && open < 1) {
		const float height = 2 * PortalRy * seam;
		const Vec foot = portal.pos - Vec { 0, PortalLift - PortalRy };
		const Vec top = foot - Vec { 0, height };
		const float bright = std::clamp(seam * (1 - open), 0.F, 1.F);
		SoftLine(Glowing, foot, top, 3 + 4 * seam, c.core, c.core, bright, bright);
		SoftLine(Glowing, foot, top, 22, c.mid, c.mid, 0.4F * bright, 0.3F * bright);
		SoftDisc(Glowing, foot, 14, c.core, 0.7F * bright, false);
		uint32_t seed = portal.seed + static_cast<uint32_t>(t / 45);
		Vec prev = foot;
		for (int i = 1; i <= 8; i++) {
			const Vec p = foot + Vec { (SeededRandom(seed) - 0.5F) * 18 * seam, -height * i / 8 };
			SoftLine(Glowing, prev, p, 1.4F, c.core, c.core, 0.9F * bright, 0.9F * bright);
			prev = p;
		}
	}
	if (open <= 0)
		return;

	const float rx = PortalRx * open * (1 + 0.03F * std::sin(t * 0.006F + phase));
	const float ry = PortalRy * (0.55F + 0.45F * open);
	const float alpha = std::min(open, 1.F) * fade;
	// The dark inside: a hole in the world, so the glow around it reads as depth.
	SoftOvalDisc(Standing, centre, rx * 0.96F, ry * 0.96F, { 3, 3, 20 }, 0.97F * alpha, 0.9F * alpha);
	// The corona: its haze, and the light it spills into the air around it.
	SoftOvalDisc(Glowing, centre, rx * 2.3F, ry * 1.5F, c.edge, (0.24F + 0.12F * pull) * breath * alpha);
	SoftOvalDisc(Glowing, centre, rx * 1.4F, ry * 1.15F, c.mid, (0.12F + 0.08F * pull) * breath * alpha);
	// The swirl: a smooth sheet of light turning into the eye.
	PortalVortex(centre, rx, ry, spin, c, alpha, pull);
	// The rim: a bright edge, a wide soft one, and tongues of blue fire licking off it.
	SoftOval(Glowing, centre, rx, ry, 5, c.mid, (0.8F + 0.2F * pull) * breath * alpha, 0.015F, portal.seed + static_cast<uint32_t>(t / 60));
	SoftOval(Glowing, centre, rx, ry, 18, c.mid, 0.25F * breath * alpha);
	SoftOval(Glowing, centre, rx * 0.97F, ry * 0.97F, 2, c.core, 0.65F * alpha);
	{
		std::vector<FlameSite> rim;
		for (int i = 0; i < 24; i++) {
			const float a = 2 * Pi * i / 24;
			const Vec out { std::cos(a), std::sin(a) };
			rim.push_back({ centre + Vec { out.x * rx, out.y * ry }, out, 1.F, 0.6F + 0.4F * std::max(0.F, -out.y) });
		}
		DrawFire(rim, Scaled(140), 1.2F + 0.5F * pull, portal.seed, c.core, c.mid, c.edge, (1.5F + 0.8F * pull) * alpha);
	}
	// The eye: the light at the bottom of the hole.
	const float eye = 0.55F + 0.3F * std::sin(t * 0.009F + phase) + 0.5F * pull;
	SoftDisc(Glowing, centre, 9 + 4 * pull, c.core, eye * alpha, false);
	SoftDisc(Glowing, centre, 24, c.mid, 0.35F * eye * alpha, false);
	// Motes circling it in the air.
	PortalOrbit(portal, centre, rx, ry, c, alpha);
	// A hero arriving: the whole portal flares and the light runs out over the floor.
	if (portal.arrived >= 0 && portal.arrived < PortalArriveMs) {
		const float flare = 1 - portal.arrived / PortalArriveMs;
		SoftOvalDisc(Glowing, centre, rx * 1.4F, ry * 1.15F, c.core, 0.8F * flare * flare);
		SoftDisc(Ground, portal.pos, PortalSealRadius * 1.6F * (1 - flare * 0.5F), c.mid, 0.4F * flare, true);
	}
}

/** @brief The red portal's slow throb, 0 to 1: a heavy beat, a softer one after it, then a long quiet; in time with its ripples. */
float RedPortalThrob(const PortalFx &portal)
{
	const float x = std::fmod(std::max(0.F, RedPortalPulseMs * 2 - portal.beat), RedPortalPulseMs) / RedPortalPulseMs;
	const auto bump = [](float d, float w) { return std::exp(-(d * d) / (w * w)); };
	const float swell = 0.2F * (0.5F + 0.5F * std::cos(2 * Pi * x));
	return std::min(1.F, bump(x, 0.07F) + bump(x - 1, 0.07F) + 0.55F * bump(x - 0.17F, 0.06F) + swell);
}

/** @brief The cracks the red portal's heat has broken in the floor: charred, and glowing with lava that pulses out along them. */
void RedPortalFloorCracks(const PortalFx &portal, const Colours &c, float reveal, float glow, float throb, float fade)
{
	const float reach = 0.55F + 1.9F * reveal;
	for (const std::array<Vec, 2> &segment : portal.cracks) {
		const Vec mid = (segment[0] + segment[1]) * 0.5F;
		const float d = Length(Vec { mid.x, mid.y * 2 }) / RedPortalSealRadius;
		if (d > reach)
			continue;
		const Vec a = portal.pos + segment[0];
		const Vec b = portal.pos + segment[1];
		SoftLine(GroundDark, a, b, 6, HellChar, HellChar, 0.9F * fade, 0.9F * fade);
		// The heat runs out along them with each throb, and dims toward their ends.
		const float pump = 0.5F + 0.5F * std::cos(2 * Pi * (1 - throb) * 0.5F + d * 2.2F - AmbientTime * 0.0012F);
		const float heat = 1.4F * glow * fade * std::max(0.F, 1.15F - 0.4F * d) * (0.55F + 0.45F * pump) * (0.75F + 0.5F * throb);
		const Rgb colour = Mix(c.mid, HellEmber, 0.3F + 0.5F * pump * throb);
		SoftLine(Ground, a, b, 2.4F, colour, colour, std::min(1.F, heat), std::min(1.F, heat));
		SoftLine(Ground, a, b, 10, c.mid, c.mid, 0.3F * heat, 0.3F * heat);
	}
}

/**
 * @brief Lazarus's red portal: a hellgate, not a tinted town portal. Its seal, a toothed pentagram, burns into the floor
 * and the floor cracks and glows round it; a fissure of fire tears open into a black-hearted vortex of crimson and ember
 * fire, larger than the town portal, turning the other way and slower, that throbs like a heart, licks flame and
 * breathes embers, ash and black smoke (Curtis 2026-10-31).
 */
void DrawRedPortal(const PortalFx &portal)
{
	const Colours c = PortalColours(portal);
	const PortalMetrics m = MetricsOf(portal);
	const Vec centre = portal.pos - Vec { 0, m.lift };
	const float t = AmbientTime;
	const float phase = static_cast<float>(portal.seed % 89);
	const float pull = portal.pull;
	const float burn = std::clamp(portal.age / m.sealMs, 0.F, 1.F);
	const float seam = EaseOut((portal.age - (m.tearStart - 380)) / 380);
	float open = portal.age < m.tearStart ? 0.F : EaseOutBack((portal.age - m.tearStart) / (m.openMs - m.tearStart));
	float fade = 1;
	if (portal.closing >= 0) {
		const float shut = std::clamp(portal.closing / m.closeMs, 0.F, 1.F);
		open = 1 - shut * shut;
		fade = 1 - shut * 0.6F;
	}
	// The throb comes in once the portal stands.
	const float settled = std::clamp((portal.age - m.tearStart) / 900, 0.F, 1.F);
	const float throb = RedPortalThrob(portal) * settled;
	const float heave = 0.8F + 0.35F * throb + 0.3F * pull;
	const float spin = -(t * (0.0016F + 0.0026F * pull) + phase);

	// The floor: scorched black under it, cracked and glowing round it, and the seal burnt in.
	SoftDisc(GroundDark, portal.pos, m.seal * (0.5F + 0.8F * EaseOut(burn)), HellChar, 0.6F * fade, true);
	if (portal.age >= m.tearStart - 150)
		RedPortalFloorCracks(portal, c, EaseOut((portal.age - m.tearStart + 150) / 700), 0.6F + 0.4F * pull, throb, fade);
	std::vector<Vec> fronts;
	const float sealAlpha = (portal.age >= m.openMs ? 0.6F + 0.2F * pull : 1.F) * fade;
	BurnStrokes(portal.pos, m.seal, burn, 3.F, c, sealAlpha, throb, fronts);
	for (const Vec &front : fronts) {
		SoftDisc(Ground, front, 9, HellFlame, 0.9F, true);
		DrawFire({ { front, { 0, 0 }, 1.F, 0.8F }, { front, { 0, 0 }, 1.F, 0.8F } }, 9, 0.9F, portal.seed + static_cast<uint32_t>(front.x * 7 + front.y * 13), HellFlame, HellEmber, c.mid, 2.F);
	}
	if (open > 0) {
		SoftDisc(Ground, portal.pos, m.seal * (1.05F + 0.3F * pull) * std::min(open, 1.F), c.mid, (0.18F + 0.14F * throb + 0.12F * pull) * fade, true);
		SoftDisc(Ground, portal.pos, TileRadius * 1.1F * open, HellEmber, (0.16F + 0.12F * throb) * fade, true);
	}
	// Flames standing up from the star's points as it opens, and again when a hero arrives.
	const float raysAge = portal.arrived >= 0 && portal.arrived < PortalRaysMs ? portal.arrived : portal.age - m.tearStart;
	if (raysAge >= 0 && raysAge < PortalRaysMs && portal.closing < 0) {
		const float k = raysAge / PortalRaysMs;
		const Colours flame { HellFlame, HellEmber, c.mid };
		PortalRays(portal.pos, m.seal * 0.9F, 5, 170 * EaseOut(k * 3) * (1 - k * k), flame, 1 - k, Pi / 2);
		PortalRays(portal.pos, m.seal * 1.15F, 10, 90 * EaseOut(k * 3) * (1 - k * k), c, 0.7F * (1 - k), Pi / 2 + Pi / 10);
	}

	// The seam: a fissure of fire standing on the tile, which the portal tears open from.
	if (seam > 0 && open < 1) {
		const float height = 2 * m.ry * seam;
		const Vec foot = portal.pos - Vec { 0, m.lift - m.ry };
		const Vec top = foot - Vec { 0, height };
		const float bright = std::clamp(seam * (1 - open), 0.F, 1.F);
		SoftLine(Glowing, foot, top, 3 + 5 * seam, HellFlame, c.core, bright, 0.7F * bright);
		SoftLine(Glowing, foot, top, 26, c.mid, c.edge, 0.45F * bright, 0.25F * bright);
		SoftDisc(Glowing, foot, 18, HellEmber, 0.7F * bright, false);
		std::vector<FlameSite> sites;
		for (int i = 0; i <= 6; i++)
			sites.push_back({ foot - Vec { 0, height * static_cast<float>(i) / 6 }, { i % 2 == 0 ? -1.F : 1.F, 0 }, 1.F, 0.7F });
		DrawFire(sites, Scaled(70), 1.1F, portal.seed * 3U, HellFlame, HellEmber, c.mid, 1.8F * bright);
	}
	if (open <= 0)
		return;

	const float rx = m.rx * open * (1 + 0.04F * throb + 0.02F * std::sin(t * 0.005F + phase));
	const float ry = m.ry * (0.55F + 0.45F * open) * (1 + 0.025F * throb);
	const float alpha = std::min(open, 1.F) * fade;
	// A pall of dark round it, and the black hole of it: a hole in the world, so the fire round it reads as depth.
	SoftOvalDisc(Standing, centre - Vec { 0, ry * 0.3F }, rx * 2.3F, ry * 1.7F, { 6, 2, 2 }, 0.3F * alpha);
	SoftOvalDisc(Standing, centre, rx * 0.97F, ry * 0.97F, { 10, 0, 0 }, 0.98F * alpha, 0.92F * alpha);
	// The corona: its haze, and the light it spills into the air around it.
	SoftOvalDisc(Glowing, centre, rx * 2.2F, ry * 1.45F, c.edge, (0.22F + 0.12F * pull) * heave * alpha);
	SoftOvalDisc(Glowing, centre, rx * 1.35F, ry * 1.12F, c.mid, (0.05F + 0.08F * pull) * heave * alpha);
	// The swirl, turning the other way from the town portal's, and slower: dark bands of blood and ember over the black.
	const Colours swirl { { 230, 96, 24 }, { 120, 12, 5 }, { 30, 1, 1 } };
	PortalVortex(centre, rx, ry, spin, swirl, alpha * (0.45F + 0.25F * throb), pull);
	// The rim: a ragged, flickering edge, and a crown of hellfire licking off it, tallest over its top.
	SoftOval(Glowing, centre, rx, ry, 6, c.mid, (0.85F + 0.15F * pull) * heave * alpha, 0.045F, portal.seed + static_cast<uint32_t>(t / 45));
	SoftOval(Glowing, centre, rx, ry, 22, c.edge, 0.35F * heave * alpha);
	SoftOval(Glowing, centre, rx * 0.97F, ry * 0.97F, 2, HellEmber, 0.6F * alpha);
	{
		std::vector<FlameSite> rim;
		for (int i = 0; i < 28; i++) {
			const float a = 2 * Pi * static_cast<float>(i) / 28;
			const Vec out { std::cos(a), std::sin(a) };
			rim.push_back({ centre + Vec { out.x * rx, out.y * ry }, out, 1.F, 0.7F + 0.6F * std::max(0.F, -out.y) });
		}
		DrawFire(rim, Scaled(200), 1.45F + 0.5F * pull, portal.seed, { 255, 176, 84 }, { 222, 44, 10 }, { 110, 6, 4 }, (1.4F + 0.6F * throb + 0.8F * pull) * alpha);
	}
	// A tongue of flame licking up off the rim, now and then.
	if (portal.lick >= 0 && portal.closing < 0) {
		const float k = portal.lick / RedPortalLickMs;
		const float rise = std::sin(Pi * std::clamp(k, 0.F, 1.F));
		std::vector<FlameSite> tongue;
		for (int i = -2; i <= 2; i++) {
			const float a = portal.lickAngle + 0.12F * static_cast<float>(i);
			const Vec out { std::cos(a), std::sin(a) };
			tongue.push_back({ centre + Vec { out.x * rx, out.y * ry }, out, 1.F - 0.25F * static_cast<float>(std::abs(i)), 2.8F * rise });
		}
		DrawFire(tongue, Scaled(70), 1.6F, portal.seed ^ static_cast<uint32_t>(portal.lickAngle * 1000), HellFlame, HellEmber, c.mid, 2.6F * rise * alpha);
	}
	// The eye: molten, deep in the hole, swelling with each throb.
	const float eye = 0.5F + 0.45F * throb + 0.5F * pull;
	SoftDisc(Glowing, centre, 7 + 4 * throb + 4 * pull, HellEmber, eye * alpha, false);
	SoftDisc(Glowing, centre, 24, c.mid, 0.3F * eye * alpha, false);
	// A hero arriving: the whole portal flares and the light runs out over the floor.
	if (portal.arrived >= 0 && portal.arrived < PortalArriveMs) {
		const float flare = 1 - portal.arrived / PortalArriveMs;
		SoftOvalDisc(Glowing, centre, rx * 1.4F, ry * 1.15F, HellEmber, 0.8F * flare * flare);
		SoftDisc(Ground, portal.pos, m.seal * 1.6F * (1 - flare * 0.5F), c.mid, 0.4F * flare, true);
	}
}

void DrawPortals()
{
	for (const auto &[missile, portal] : Portals) {
		if (portal.red)
			DrawRedPortal(portal);
		else
			DrawPortal(portal);
	}
	for (const PortalFx &portal : ClosingPortals) {
		if (portal.red)
			DrawRedPortal(portal);
		else
			DrawPortal(portal);
	}
}

void DrawMiasmas()
{
	for (const MiasmaFx &fx : Miasmas) {
		const float grown = EaseOut(fx.age / MiasmaGrowMs);
		const float fade = std::clamp((fx.life - fx.age) / MiasmaFadeMs, 0.F, 1.F);
		const float r = fx.radius * (0.5F + 0.5F * grown);
		// Lumps of it, offset from the middle so it never lies as a perfect circle.
		for (uint32_t i = 0; i < 7; i++) {
			const float angle = Hash01(fx.seed, i) * 2 * Pi + (fx.kind == MiasmaKind::Gas ? AmbientTime * 0.0004F * (i % 2 == 0 ? 1.F : -1.F) : 0.F);
			const float d = Hash01(fx.seed, i + 20) * r * 0.5F;
			const Vec c = fx.pos + Vec { std::cos(angle) * d, std::sin(angle) * d * 0.5F };
			const float rr = r * (0.45F + 0.25F * Hash01(fx.seed, i + 40));
			const float shimmer = std::sin(AmbientTime * 0.004F + static_cast<float>(i) * 1.9F);
			switch (fx.kind) {
			case MiasmaKind::Acid:
				SoftBlob(GroundDark, c, rr, rr * 0.5F, { 26, 44, 6 }, 0.55F * fade);
				SoftBlob(Ground, c, rr * 0.8F, rr * 0.4F, { 110, 170, 30 }, (0.16F + 0.06F * shimmer) * fade);
				break;
			case MiasmaKind::Gas:
				SoftBlob(GroundDark, c, rr, rr * 0.5F, { 38, 58, 12 }, 0.3F * fade);
				SoftBlob(Dark, c + Vec { 0, -12 }, rr, rr * 0.55F, { 70, 104, 28 }, (0.2F + 0.04F * shimmer) * fade);
				SoftBlob(Glowing, c + Vec { 0, -18 }, rr * 0.8F, rr * 0.45F, { 90, 140, 30 }, (0.1F + 0.03F * shimmer) * fade);
				break;
			case MiasmaKind::Bog:
				SoftBlob(GroundDark, c, rr * 1.1F, rr * 0.55F, { 18, 26, 8 }, 0.7F * fade);
				SoftBlob(Ground, c, rr * 0.7F, rr * 0.35F, { 60, 92, 28 }, (0.1F + 0.03F * shimmer) * fade);
				break;
			}
		}
		if (fx.kind == MiasmaKind::Acid)
			SoftRing(Ground, fx.pos, r * 0.92F, 4, { 170, 230, 60 }, 0.22F * fade, 0.08F, fx.seed);
		if (fx.kind == MiasmaKind::Bog) {
			// Its edge is a dark muddy lip with reeds poking out of it.
			SoftRing(GroundDark, fx.pos, r * 0.95F, 10, { 16, 22, 8 }, 0.55F * fade, 0.12F, fx.seed);
			for (uint32_t i = 0; i < 9; i++) {
				const float angle = Hash01(fx.seed, i + 60) * 2 * Pi;
				const float d = r * (0.75F + 0.25F * Hash01(fx.seed, i + 80));
				const Vec foot = fx.pos + Vec { std::cos(angle) * d, std::sin(angle) * d * 0.5F };
				const float sway = 2 * std::sin(AmbientTime * 0.002F + static_cast<float>(i));
				SoftLine(Dark, foot, foot + Vec { sway, -(14 + 10 * Hash01(fx.seed, i + 90)) * grown }, 2.2F, { 34, 42, 16 }, { 74, 90, 40 }, 0.9F * fade, 0.7F * fade);
			}
		}
	}
}

void DrawLobs()
{
	const Colours venom = ColoursOf(Element::Poison);
	for (const LobFx &fx : Lobs) {
		float z = 0;
		const Vec ground = LobAt(fx, z);
		const Vec at = ground + Vec { 0, -z - 6 };
		const float angle = fx.spin * fx.age / 1000;
		const Vec dir { std::cos(angle), std::sin(angle) };
		SoftDisc(GroundDark, ground, 7, { 0, 0, 0 }, 0.35F, true);
		switch (fx.kind) {
		case LobKind::Flask:
			SoftDisc(Dark, at, 6.5F, { 40, 66, 20 }, 0.95F, false, 0.9F);
			SoftDisc(Glowing, at + Vec { 0, 1.5F }, 4.5F, venom.mid, 0.75F, false);
			SoftLine(Dark, at + dir * 4, at + dir * 10, 3.2F, { 150, 160, 150 }, { 100, 110, 100 }, 0.95F, 0.95F);
			SoftDisc(Dark, at + dir * 11, 2, { 110, 80, 50 }, 0.95F, false, 0.9F);
			SoftDisc(Glowing, at + Vec { -2, -2 }, 1.6F, { 240, 255, 220 }, 0.8F, false);
			break;
		case LobKind::Seed:
			SoftDisc(Dark, at, 7, { 52, 80, 18 }, 0.95F, false, 0.9F);
			SoftDisc(Dark, at + Vec { 1.5F, -1.5F }, 5, { 120, 160, 40 }, 0.9F, false, 0.5F);
			SoftLine(Dark, at - dir * 6, at + dir * 6, 1.5F, { 30, 46, 10 }, { 30, 46, 10 }, 0.8F, 0.8F);
			SoftDisc(Glowing, at, 11, venom.mid, 0.18F, false);
			break;
		case LobKind::Canister:
			SoftDisc(Dark, at, 7, { 80, 84, 86 }, 0.97F, false, 0.95F);
			SoftLine(Dark, at - dir * 7, at + dir * 7, 3, { 40, 42, 44 }, { 40, 42, 44 }, 0.95F, 0.95F);
			SoftDisc(Glowing, at + dir * 5, 2.5F, venom.core, 0.9F, false);
			SoftDisc(Glowing, at + dir * 5, 9, venom.mid, 0.3F, false);
			break;
		case LobKind::Bomb: {
			// A round black bomb, its fuse burning at the tip.
			const Colours fire = ColoursOf(Element::Fire);
			SoftDisc(Dark, at, 6.5F, { 34, 30, 28 }, 0.97F, false, 0.95F);
			SoftDisc(Dark, at + Vec { -1.5F, -1.5F }, 2.5F, { 90, 86, 80 }, 0.6F, false, 0.5F);
			SoftLine(Dark, at + dir * 5, at + dir * 9, 1.4F, { 120, 100, 70 }, { 120, 100, 70 }, 0.9F, 0.9F);
			SoftDisc(Glowing, at + dir * 9.5F, 2.2F, fire.core, 0.95F, false);
			SoftDisc(Glowing, at + dir * 9.5F, 7, fire.mid, 0.35F, false);
			break;
		}
		case LobKind::Spark: {
			// A crackling ball of lightning, flickering as it turns.
			const Colours storm = ColoursOf(Element::Lightning);
			const float flicker = 0.75F + 0.25F * std::sin(fx.age * 0.05F);
			SoftDisc(Glowing, at, 12, storm.mid, 0.3F * flicker, false);
			SoftDisc(Glowing, at, 5, storm.core, 0.95F, false);
			SoftLine(Glowing, at - dir * 7, at + dir * 7, 1.2F, storm.core, storm.edge, 0.8F * flicker, 0.4F);
			SoftLine(Glowing, at - Vec { -dir.y, dir.x } * 6, at + Vec { -dir.y, dir.x } * 6, 1.2F, storm.core, storm.edge, 0.6F * flicker, 0.3F);
			break;
		}
		}
	}
}

/**
 * @brief The thorns bursts: dark red spikes stabbing out of a body all round, held a moment and drawn back in, each with
 * a thin red sheen along its lit side. Only a dim red glow at the heart: no flash.
 */
void DrawThorns()
{
	constexpr Rgb Root { 60, 6, 10 };
	constexpr Rgb Shade { 116, 12, 18 };
	constexpr Rgb Face { 168, 22, 26 };
	constexpr Rgb Lit { 226, 52, 44 };
	constexpr Rgb Tip { 255, 128, 104 };
	for (const ThornsFx &fx : ThornBursts) {
		const float t = fx.age / fx.life;
		// Drawn back in over the last half, fading as they go.
		const float back = std::clamp((t - 0.5F) / 0.5F, 0.F, 1.F);
		const float alpha = 1 - back * back;
		SoftDisc(Glowing, fx.body, 13 * fx.scale, { 190, 18, 22 }, 0.28F * alpha, false);
		for (const ThornSpike &spike : fx.spikes) {
			const float local = fx.age - spike.delay;
			if (local <= 0)
				continue;
			const float reach = std::min(EaseOutBack(local / 75.F), 1.08F) * (1 - back);
			const float length = spike.length * fx.scale * reach;
			if (length < 1)
				continue;
			const Vec side = Vec { -spike.dir.y, spike.dir.x } * (spike.width * 0.5F * fx.scale);
			const Vec root = fx.body + spike.dir * (4 * fx.scale);
			const Vec tip = root + spike.dir * length;
			const float a = 0.95F * alpha;
			// Two faces, shadowed and lit, meeting along its spine.
			const int r0 = Dark.add(ToScreen(root - side), Root, a);
			const int r1 = Dark.add(ToScreen(root), Face, a);
			const int r2 = Dark.add(ToScreen(root + side), Shade, a);
			const int shadeTip = Dark.add(ToScreen(tip), Shade, a);
			const int litTip = Dark.add(ToScreen(tip), Lit, a);
			Dark.tri(r0, r1, shadeTip);
			Dark.tri(r1, r2, litTip);
			SoftLine(Glowing, root + side * 0.5F, tip, 1.5F * fx.scale, Lit, Tip, 0.2F * alpha, 0.5F * alpha);
		}
	}
}

void DrawHalos()
{
	const float t = AmbientTime;
	for (const Halo &halo : Halos) {
		const Vec pos = halo.pos;
		const float r = halo.radius;
		const float phase = static_cast<float>(halo.seed % 97);
		switch (halo.rank) {
		case Rank::Normal:
			break;
		// Magic and rare monsters get no ring on the ground (Curtis: rings break immersion), only a faint glow at
		// their feet and a few motes; their name colour says the rest, as in POE2.
		case Rank::Magic: {
			const float pulse = 0.75F + 0.25F * std::sin(t * 0.004F + phase);
			SoftDisc(Glowing, pos, r * 1.3F, { 60, 80, 200 }, 0.06F * pulse, true);
			break;
		}
		case Rank::Rare: {
			const Rgb glow = halo.prismatic ? Hue(t * 0.0005F + phase * 0.1F) : Rgb { 200, 130, 30 };
			const float pulse = 0.8F + 0.2F * std::sin(t * 0.003F + phase);
			SoftDisc(Glowing, pos, r * 1.4F, glow, 0.09F * pulse, true);
			break;
		}
		case Rank::Unique:
		case Rank::Boss: {
			const bool boss = halo.rank == Rank::Boss;
			const Colours c = boss ? Colours { { 255, 230, 210 }, { 255, 60, 35 }, { 140, 10, 10 } } : Colours { { 255, 235, 200 }, { 255, 130, 40 }, { 170, 50, 10 } };
			const float spin = t * 0.0008F + phase;
			const float pulse = 0.85F + 0.15F * std::sin(t * 0.005F + phase);
			SoftDisc(Dark, pos, r, { 10, 4, 4 }, 0.3F, true);
			SoftDisc(Glowing, pos, r * 1.25F, c.edge, 0.25F * pulse, true);
			SoftRing(Glowing, pos, r, 3, c.mid, 0.9F * pulse, 0, 1);
			SoftRing(Glowing, pos, r, 12, c.mid, 0.25F * pulse, 0, 1);
			SoftRing(Glowing, pos, r * 0.62F, 1.5F, c.core, 0.6F, 0, 1, 8, -spin * 1.5F);
			const int glyphs = boss ? 10 : 8;
			for (int i = 0; i < glyphs; i++) {
				const float a = spin + 2 * Pi * i / glyphs;
				DrawGlyph(OnGround(pos, r * 0.81F, a), r * 0.085F, a + Pi / 2, (halo.seed + static_cast<uint32_t>(i) * 2654435761U) | 1, c.core, 0.85F * pulse);
			}
			if (boss)
				SoftLine(Glowing, pos, pos - Vec { 0, 170 }, r * 1.1F, c.mid, c.edge, 0.12F * pulse, 0);
			break;
		}
		}
	}
}

/** @brief A cubic Bezier curve. */
Vec Bezier(Vec p0, Vec p1, Vec p2, Vec p3, float t)
{
	const float u = 1 - t;
	return p0 * (u * u * u) + p1 * (3 * u * u * t) + p2 * (3 * u * t * t) + p3 * (t * t * t);
}

/** @brief The quest marker's two outlines in its own units: a "!" with a rounded, pointed top and curved sides, and its dot. */
const std::array<Outline, 2> &QuestGlyph()
{
	static const std::array<Outline, 2> glyph = [] {
		std::array<Outline, 2> result;
		Outline &stem = result[0];
		const Vec top { 0, -24.5F };
		const Vec shoulder { 6.2F, -17.8F };
		const Vec point { 0, 6.8F };
		constexpr int ArchSteps = 8;
		constexpr int SideSteps = 18;
		std::vector<Vec> right;
		for (int i = 0; i < ArchSteps; i++) {
			const float s = static_cast<float>(i) / ArchSteps;
			right.push_back(Bezier(top, { 1.6F, -23.4F }, { 5.2F, -21.2F }, shoulder, s));
		}
		for (int i = 0; i < SideSteps; i++) {
			const float s = static_cast<float>(i) / SideSteps;
			right.push_back(Bezier(shoulder, { 6.9F, -12 }, { 2.4F, -1.5F }, point, s));
		}
		stem.points = right;
		stem.points.push_back(point);
		for (size_t i = right.size() - 1; i >= 1; i--)
			stem.points.push_back({ -right[i].x, right[i].y });
		Outline &dot = result[1];
		constexpr int DotSteps = 28;
		for (int i = 0; i < DotSteps; i++) {
			const float angle = -Pi / 2 + 2 * Pi * i / DotSteps;
			const float c = std::cos(angle);
			const float s = std::sin(angle);
			const auto curve = [](float v) { return (v < 0 ? -1.F : 1.F) * std::pow(std::abs(v), 1.25F); };
			dot.points.push_back({ 4.3F * curve(c), 14.3F + 4.5F * curve(s) });
		}
		stem.finish();
		dot.finish();
		return result;
	}();
	return glyph;
}

/**
 * @brief A quest marker: a black "!" shaped like the letters of the Diablo logo, its outline burning in like a line of a
 * summoning circle when it appears, then catching fire, flames pouring up off its top and licking off its sides. Hellfire
 * for a quest to give, gold fire when the hero has what the towner wants.
 */
void DrawQuestMarks()
{
	const float t = AmbientTime;
	constexpr float DrawMs = 650;
	constexpr float IgniteMs = 450;
	constexpr float K = 1.4F;
	const std::array<Outline, 2> &glyph = QuestGlyph();
	for (const QuestMark &mark : QuestMarks) {
		const Vec c = mark.pos;
		const uint32_t seed = static_cast<uint32_t>(mark.phase) * 7919U + 17;
		const float drawn = EaseOut(mark.age / DrawMs);
		const float lit = std::clamp((mark.age - DrawMs * 0.6F) / IgniteMs, 0.F, 1.F);
		const float flicker = 0.85F + 0.15F * (SmoothNoise(seed, t * 0.012F) * 0.6F + SmoothNoise(seed + 5, t * 0.031F) * 0.4F);
		const Rgb heart = mark.reward ? Rgb { 255, 250, 220 } : Rgb { 255, 240, 170 };
		const Rgb body = mark.reward ? Rgb { 255, 180, 45 } : Rgb { 255, 105, 18 };
		const Rgb tip = mark.reward ? Rgb { 190, 80, 8 } : Rgb { 160, 18, 4 };
		const Rgb rim = mark.reward ? Rgb { 255, 215, 120 } : Rgb { 255, 150, 55 };
		const Rgb face = mark.reward ? Rgb { 34, 22, 8 } : Rgb { 18, 5, 4 };
		const Rgb core = mark.reward ? Rgb { 110, 64, 14 } : Rgb { 80, 12, 5 };

		std::array<Outline, 2> shape = glyph;
		for (Outline &outline : shape) {
			for (Vec &v : outline.points)
				v = c + v * K;
		}
		const Outline &stem = shape[0];
		const Outline &dot = shape[1];

		// A dark halo so the black glyph reads against the town, and the fire's light around it.
		SoftDisc(Dark, c + Vec { 0, -3 } * K, 24 * K, { 4, 1, 1 }, 0.4F * drawn, false);
		SoftDisc(Glowing, c + Vec { 0, -10 } * K, 28 * K, tip, (0.04F + 0.06F * lit) * flicker, false);

		// The black face, faintly molten down its middle.
		const auto fill = [&](const Outline &outline, Vec middle) {
			const int centre = Dark.add(ToScreen(middle), Mix(face, core, 0.3F), 0.96F * drawn);
			const int first = static_cast<int>(Dark.vertices.size());
			for (const Vec &v : outline.points)
				Dark.add(ToScreen(v), face, 0.96F * drawn);
			const int n = static_cast<int>(outline.points.size());
			for (int i = 0; i < n; i++)
				Dark.tri(centre, first + i, first + (i + 1) % n);
		};
		fill(stem, c + Vec { 0, -9 } * K);
		fill(dot, c + Vec { 0, 14.3F } * K);
		SoftLine(Glowing, c + Vec { 0, -19 } * K, c + Vec { 0, 1 } * K, 1.4F * K, core, core, 0.2F * lit * flicker, 0.05F * lit);
		SoftDisc(Glowing, c + Vec { 0, 14.3F } * K, 1.6F * K, core, 0.3F * lit * flicker, false);

		// The outline burns in from the top of each part down both sides at once, then glows on, its light crawling
		// along it: a hot white thread in a burning rim with a red heat haze outside.
		const float stemShown = std::clamp(drawn / 0.75F, 0.F, 1.F);
		const float dotShown = std::clamp((drawn - 0.75F) / 0.25F, 0.F, 1.F);
		for (int part = 0; part < 2; part++) {
			const Outline &outline = part == 0 ? stem : dot;
			const float shown = part == 0 ? stemShown : dotShown;
			if (shown <= 0)
				continue;
			StrokeOutline(Glowing, outline, 2.6F * K, 5.5F * K, tip, 0.4F * flicker, shown, seed + part * 3, 0.5F);
			StrokeOutline(Glowing, outline, 0.5F * K, 2.1F * K, rim, 0.92F, shown, seed + part * 3 + 1, 0.3F);
			StrokeOutline(Glowing, outline, 0.5F * K, 0.8F * K, heart, 0.6F, shown, seed + part * 3 + 2, 0.3F);
			if (shown >= 1)
				continue;
			// A pen of fire at each head as it burns round.
			const size_t n = outline.points.size();
			for (size_t i = 0; i < n; i++) {
				const size_t j = (i + 1) % n;
				const float ra = outline.reach[i];
				const float rb = outline.reach[j];
				if ((ra <= shown) == (rb <= shown))
					continue;
				const float f = std::clamp((shown - ra) / (rb - ra), 0.F, 1.F);
				const Vec head = outline.points[i] + (outline.points[j] - outline.points[i]) * f;
				SoftDisc(Glowing, head, 4 * K, heart, 0.9F, false);
				SoftDisc(Glowing, head, 9 * K, body, 0.35F, false);
			}
		}

		// Then it catches: fire pours up off the top and licks off the upper sides and the dot.
		if (lit <= 0)
			continue;
		std::vector<FlameSite> sites;
		const size_t n = stem.points.size();
		for (size_t i = 0; i < n; i++) {
			const Vec local = (stem.points[i] - c) * (1 / K);
			if (local.y > -2)
				continue;
			const float topness = std::clamp((-local.y - 2) / 21.F, 0.F, 1.F);
			const bool arch = local.y < -17.4F;
			sites.push_back({ stem.points[i], stem.normals[i], arch ? 3.F : 0.25F + 1.1F * topness, arch ? 1.F : 0.3F + 0.35F * topness });
		}
		for (size_t i = 0; i < dot.points.size(); i++) {
			if (dot.normals[i].y < -0.3F)
				sites.push_back({ dot.points[i], dot.normals[i], 0.3F, 0.3F });
		}
		DrawFire(sites, 170, K, seed, heart, body, tip, EaseOut(lit) * flicker);
	}
}

/** @brief The Atmosphere option's air: haze and dust glowing where the light falls, flies, falling drops. */
/**
 * @brief A dead leaf, in the shape of one: a blade pointed at both ends and widest below its middle, on a short stem,
 * its two halves in two shades so the rib down its middle shows. A short thick line read as a rectangle (Curtis
 * 2026-11-14).
 * @param length From the foot of the blade to its tip, in world pixels.
 * @param turn Which way it points on the ground.
 * @param roll How far it has rolled about its own length: its breadth is that angle's cosine.
 */
void DrawLeafShape(Batch &batch, Vec centre, float length, float turn, float roll, Rgb colour, float alpha)
{
	// Along the blade (from its foot, as a share of its length) and its half breadth there.
	static constexpr std::array<std::array<float, 2>, 7> Blade { { { -0.5F, 0.F }, { -0.36F, 0.17F }, { -0.16F, 0.27F }, { 0.06F, 0.26F }, { 0.26F, 0.17F }, { 0.41F, 0.08F }, { 0.5F, 0.F } } };
	const Vec c = ToScreen(centre);
	const float size = length * CameraScale;
	// It lies near enough flat on the ground, which the view looks down on.
	const Vec along { std::cos(turn), std::sin(turn) * 0.62F };
	const Vec across { -std::sin(turn), std::cos(turn) * 0.62F };
	const float lean = std::cos(roll);
	const float breadth = std::max(std::abs(lean), 0.32F);
	// The underside is the paler one, and the half turned up takes more light.
	const float pale = lean < 0 ? 1.18F : 1.F;
	const auto shade = [&](float by) {
		return Rgb { static_cast<uint8_t>(std::min(255.F, colour.r * by * pale)), static_cast<uint8_t>(std::min(255.F, colour.g * by * pale)), static_cast<uint8_t>(std::min(255.F, colour.b * by * pale)) };
	};
	constexpr float Soft = 0.7F;
	for (const float side : { 1.F, -1.F }) {
		const Rgb tone = shade(side > 0 ? 1.F : 0.66F);
		int rib = -1;
		int edge = -1;
		int out = -1;
		for (const std::array<float, 2> &station : Blade) {
			const Vec onRib = c + along * (station[0] * size);
			const float half = station[1] * size * breadth;
			// At the two points the soft edge runs on past the end.
			const Vec past = station[1] == 0 ? along * (station[0] < 0 ? -Soft : Soft) : across * (side * Soft);
			const int nextRib = batch.add(onRib, tone, alpha);
			const int nextEdge = batch.add(onRib + across * (side * half), tone, alpha);
			const int nextOut = batch.add(onRib + across * (side * half) + past, tone, 0);
			if (rib >= 0) {
				batch.tri(rib, edge, nextEdge);
				batch.tri(rib, nextEdge, nextRib);
				batch.tri(edge, out, nextOut);
				batch.tri(edge, nextOut, nextEdge);
			}
			rib = nextRib;
			edge = nextEdge;
			out = nextOut;
		}
	}
	// The stem, and the rib a shade darker down the middle.
	const Rgb dark = shade(0.5F);
	const Vec foot = centre - Vec { along.x, along.y } * (0.5F * length);
	SoftLine(batch, foot, foot - Vec { along.x, along.y } * (0.24F * length), 0.9F, dark, dark, alpha, alpha * 0.8F);
	if (breadth > 0.5F)
		SoftLine(batch, foot, centre + Vec { along.x, along.y } * (0.34F * length), 0.6F, dark, dark, alpha * 0.55F, 0);
}

/** @brief Tristram's mist, water and leaves (ideas 18 to 21), each seen by the light that falls on it. */
void DrawTownAir()
{
	if (!Fogs.empty()) {
		const std::array<float, 3> tint = atmosphere::Colour("town_fog_colour", { 0.72F, 0.78F, 0.86F });
		const float thick = atmosphere::Value("town_fog_alpha", 0.09F);
		for (const Fog &fog : Fogs) {
			const hd::light::Rgb light = LightOf(fog.pos);
			const float t = fog.age / fog.life;
			// Mist is paler than the ground under it: it shows faintly even by the sky's light alone, and takes the
			// colour of a lamp or the cathedral's door. The door's is thicker, and stays a little cold.
			const float bright = std::min(0.3F + 0.7F * BrightnessOf(light), 1.F);
			const Rgb hue = InLight(tint, light);
			const float cold = fog.door ? 0.6F : 0.F;
			const Rgb colour { static_cast<uint8_t>((hue.r * (1 - cold) + 255 * tint[0] * cold) * bright), static_cast<uint8_t>((hue.g * (1 - cold) + 255 * tint[1] * cold) * bright), static_cast<uint8_t>((hue.b * (1 - cold) + 255 * tint[2] * cold) * bright) };
			// The lying mist comes and goes slowly; the door's is thickest as it leaves the doorway and thins away.
			const float shape = fog.door ? std::min(t / 0.1F, 1.F) * std::pow(1 - t, 1.4F) : std::sin(Pi * t);
			const float alpha = thick * (fog.door ? atmosphere::Value("cathedral_mist_alpha", 2.F) : 1.F) * shape;
			SoftDisc(Standing, fog.pos - Vec { 0, 5 }, fog.size + fog.grow * t, colour, alpha, true, 0);
		}
	}
	if (!Glints.empty() || !Sprays.empty()) {
		const std::array<float, 3> tint = atmosphere::Colour("town_water_colour", { 0.78F, 0.87F, 1.F });
		const float seen = atmosphere::Value("town_water_alpha", 0.5F);
		for (const Glint &glint : Glints) {
			const hd::light::Rgb light = LightOf(glint.pos);
			const float alpha = seen * std::sin(Pi * glint.age / glint.life) * std::min(1.F, 0.35F + BrightnessOf(light));
			const Rgb colour = InLight(tint, light);
			const Vec reach { glint.length, 0 };
			SoftLine(Standing, glint.pos, glint.pos + reach, 1.5F, colour, colour, alpha, 0);
			SoftLine(Standing, glint.pos, glint.pos - reach, 1.5F, colour, colour, alpha, 0);
		}
		for (const FountainDrop &spray : Sprays) {
			const hd::light::Rgb light = LightOf(spray.pos);
			const float alpha = seen * 1.2F * (1 - spray.age / spray.life) * std::min(1.F, 0.2F + BrightnessOf(light));
			Fleck(Standing, spray.pos - Vec { 0, spray.z }, 1.7F, InLight(tint, light), alpha);
		}
	}
	for (const Leaf &leaf : Leaves) {
		const hd::light::Rgb light = LightOf(leaf.pos);
		const float t = leaf.age / leaf.life;
		const float fade = std::min({ t / 0.12F, (1 - t) / 0.2F, 1.F });
		// It hops and turns as it goes.
		const float hop = leaf.hop * std::abs(std::sin(leaf.phase + leaf.age * 0.0045F));
		const float turn = leaf.phase + leaf.age * 0.011F;
		const Vec at = leaf.pos - Vec { 0, hop };
		// It rolls about its own length as it tumbles: broad when it lies flat to the eye, a sliver edge-on.
		const float roll = leaf.phase * 1.7F + leaf.age * 0.0075F;
		const Rgb colour = LitColour(leaf.colour, light, 0.24F);
		DrawLeafShape(Standing, at, leaf.length, turn, roll, colour, 0.95F * fade);
	}
}

void DrawAir()
{
	if (!AirLit)
		return;
	const FramePartScope part(FramePart::Atmosphere);
	DrawTownAir();
	if (!Wisps.empty()) {
		const std::array<float, 3> colour = atmosphere::Colour("mist_colour", { 1.F, 0.9F, 0.78F });
		// Idea 50: a fight drives the mist off, and it rolls back in the quiet after.
		const float thickness = atmosphere::Value("mist_alpha", 0.05F) * moments::MistKept();
		for (const Wisp &wisp : Wisps) {
			// Lit by the light round it: its middle and either side, so it glows on the side by a flame.
			const hd::light::Rgb a = LightOf(wisp.pos);
			const hd::light::Rgb b = LightOf(wisp.pos + Vec { wisp.size * 0.5F, 0 });
			const hd::light::Rgb c = LightOf(wisp.pos - Vec { wisp.size * 0.5F, 0 });
			const hd::light::Rgb light { (a.r * 2 + b.r + c.r) / 4, (a.g * 2 + b.g + c.g) / 4, (a.b * 2 + b.b + c.b) / 4 };
			const float bright = std::min(BrightnessOf(light), 1.2F) * SmoothStep(0.3F, 0.8F, FlameShare(wisp.pos));
			if (bright < 0.03F)
				continue;
			const float t = wisp.age / wisp.life;
			SoftDisc(Glowing, wisp.pos - Vec { 0, wisp.z }, wisp.size, InLight(colour, light), thickness * std::sin(Pi * t) * bright, false, 0);
		}
	}
	if (!Motes.empty()) {
		const std::array<float, 3> colour = atmosphere::Colour("dust_colour", { 1.F, 0.92F, 0.8F });
		for (const Mote &mote : Motes) {
			const hd::light::Rgb light = LightOf(mote.pos);
			const float seen = SmoothStep(0.1F, 0.7F, BrightnessOf(light));
			if (seen <= 0.01F)
				continue;
			const float fade = mote.settling ? std::min({ mote.age / 250.F, (mote.life - mote.age) / 900.F, 1.F }) : std::min({ mote.age / 1200.F, (mote.life - mote.age) / 1200.F, 1.F });
			// A slow glint as it turns, so it reads as a speck in the air and not as grain on the screen.
			const float glint = 0.7F + 0.3F * std::sin(AmbientTime * 0.0021F + mote.phase * 3.1F);
			// What a moment threw up is fainter: it is seen against the dark of a doorway.
			const float alpha = (mote.settling ? 0.5F : 0.8F) * seen * fade * glint;
			SoftDisc(Glowing, mote.pos - Vec { 0, mote.z }, mote.size, InLight(colour, light), alpha, false, 0.3F * alpha);
		}
	}
	for (const Drip &drip : Drips) {
		const Vec at = drip.pos - Vec { 0, drip.z };
		const Vec tail = at - Vec { 0, std::min(-drip.vz * 0.02F, 8.F) };
		if (drip.blood) {
			SoftLine(Dark, at, tail, 1.1F, drip.colour, drip.colour, 0.8F, 0.2F);
			continue;
		}
		const hd::light::Rgb light = LightOf(drip.pos);
		const float bright = std::min(BrightnessOf(light), 1.2F);
		const Rgb colour = InLight({ drip.colour.r / 255.F, drip.colour.g / 255.F, drip.colour.b / 255.F }, light);
		SoftLine(Glowing, at, tail, 0.9F, colour, colour, 0.45F * bright, 0.05F * bright);
	}
	const float t = AmbientTime * 0.001F;
	for (const Swarm &swarm : Swarms) {
		const float seen = std::clamp(BrightnessOf(LightOf(swarm.anchor)) * 2, 0.F, 1.F);
		if (seen <= 0.02F)
			continue;
		uint32_t seed = swarm.seed;
		for (int i = 0; i < swarm.count; i++) {
			// Each fly on its own wobbly loop round the body, spread wide and lifted when they scatter.
			const float radius = (5 + 7 * SeededRandom(seed)) * (1 + 3 * swarm.scatter);
			const float speed = (2.5F + 3 * SeededRandom(seed)) * (SeededRandom(seed) < 0.5F ? -1.F : 1.F);
			const float phase = 2 * Pi * SeededRandom(seed);
			const float bob = 2 * Pi * SeededRandom(seed);
			const float angle = t * speed + phase + 0.6F * std::sin(t * 7.3F + bob);
			const float z = swarm.z + 5 * std::sin(t * 2.3F + bob) + 1.5F * std::sin(t * 13.F + phase) + 25 * swarm.scatter;
			const Vec at = swarm.anchor + Vec { std::cos(angle) * radius, std::sin(angle) * radius * 0.5F - z };
			SoftDisc(Dark, at, 1.F, { 14, 11, 9 }, 0.9F * seen, false, 0.35F * seen);
		}
	}
}

/** @brief The marks fights left on the floor, in the light falling on them: under what stands on them. */
void DrawMarks()
{
	const float strength = std::min(atmosphere::Strength(atmosphere::Knob::Marks), 1.5F);
	if (!AirLit || Marks.empty() || strength <= 0)
		return;
	for (const Mark &mark : Marks) {
		// Only the marks in view: the floor mask under them is worked out pixel by pixel.
		if (OutOfView(mark.pos, mark.size + 8))
			continue;
		const float age = AmbientTime - mark.born;
		Rgb colour = mark.colour;
		float alpha = 0.8F;
		float size = mark.size;
		switch (mark.kind) {
		case MarkKind::Blood:
			// Wet and bright at first, drying darker and duller over a minute.
			colour = Mix(mark.colour, { 48, 10, 8 }, age / 60000.F);
			alpha = 0.85F;
			break;
		case MarkKind::Soot:
			alpha = 0.6F * std::clamp((240000 - age) / 60000.F, 0.F, 1.F);
			break;
		case MarkKind::Frost: {
			const float melt = std::clamp(age / 20000.F, 0.F, 1.F);
			alpha = 0.32F * (1 - melt);
			size *= 1 - 0.3F * melt;
			break;
		}
		}
		const hd::light::Rgb light = LightOf(mark.pos);
		const auto lit = [](uint8_t c, float l) { return static_cast<uint8_t>(std::clamp(static_cast<float>(c) * std::min(l, 1.F), 0.F, 255.F)); };
		const Rgb shown { lit(colour.r, light.r), lit(colour.g, light.g), lit(colour.b, light.b) };
		alpha = std::min(alpha * strength, 0.95F);
		SoftDisc(GroundDark, mark.pos, size, shown, alpha, true, alpha * 0.35F);
	}
}

/**
 * @brief The weather. Rain is seen by the light on it: every drop takes the colour and brightness of the light where it
 * falls, so it glints round the lamps and all but goes in the dark, and where it lands a few droplets jump. The sky
 * itself darkens in the HD light (hd_light's UpdateSky); nothing is laid over the screen but a breath of haze.
 */
/** @brief A lamp's own colour, deeper than the colour it lights the ground (the flame itself, not its glow). */
Rgb LampColour(const hd::light::Lamp &lamp)
{
	const float top = std::max({ lamp.colour[0], lamp.colour[1], lamp.colour[2], 0.01F });
	const auto deep = [&](int c) { return static_cast<uint8_t>(255 * std::pow(std::clamp(lamp.colour[static_cast<size_t>(c)] / top, 0.F, 1.F), 1.4F)); };
	return { deep(0), deep(1), deep(2) };
}

/**
 * @brief Idea 66 in town: the soft glow in the air round Tristram's lamps, lit windows, forge and doorways. (In the
 * dungeon the flames get theirs where they are found, ScanFlames.)
 */
void DrawLampGlow()
{
	if (leveltype != DTYPE_TOWN)
		return;
	const float glow = AirGlowAlpha();
	if (glow <= 0.004F)
		return;
	const float reach = AirGlowReach();
	std::array<hd::light::Lamp, 32> lamps;
	const int count = hd::light::Lamps(lamps.data(), static_cast<int>(lamps.size()));
	for (int i = 0; i < count; i++) {
		const hd::light::Lamp &lamp = lamps[static_cast<size_t>(i)];
		const Vec at = FloorToWorld(lamp.x, lamp.y) - Vec { 0, lamp.height * TileTall * 0.8F };
		const float radius = (16 + 46 * lamp.size) * reach;
		if (OutOfView(at, radius))
			continue;
		// Drawn over everything, so above its light it would lie over the roof's edge over a window or door, and over the
		// smithy's roof in front of the forge (Curtis 2026-11-28: the roofs over the lit houses looked odd). The eaves keep
		// the lit air under them: the glow stays round the opening and below it, and the forge's lies low in its shed.
		const float up = lamp.sheltered ? 0.3F : (lamp.window ? 0.3F : 0.45F);
		const Vec centre = lamp.sheltered ? at + Vec { 0, radius * 0.85F } : at;
		BlurredDisc(Haze, centre, radius, LampColour(lamp), glow * std::min(lamp.strength, 1.6F), up);
	}
}

/**
 * @brief Idea 66: the lit air between a bright doorway and the ground its light lands on: a soft wedge that widens and
 * fades on its way out, with a few faint streaks along it. Nothing moves in it: the dust in the air has its own.
 * It is drawn with the HD world, on the floor and under the shadows and everyone and everything that stands on it
 * (DrawFloorShafts): drawn over them it read as a lamp shining straight on Ogden in his doorway (Curtis 2026-11-14),
 * when the light comes from behind him.
 */
void DrawShafts(Batch &batch)
{
	const float strength = std::min(AirStrength(atmosphere::Knob::Shafts), 3.F);
	if (strength <= 0)
		return;
	const float peak = strength * atmosphere::Value("shaft_alpha", 0.F);
	if (peak <= 0.004F)
		return;
	const float reachBy = atmosphere::Value("shaft_reach", 1.F);
	std::array<hd::light::Lamp, 32> lamps;
	const int count = hd::light::Lamps(lamps.data(), static_cast<int>(lamps.size()));
	for (int i = 0; i < count; i++) {
		const hd::light::Lamp &lamp = lamps[static_cast<size_t>(i)];
		const float facing = std::hypot(lamp.outX, lamp.outY);
		if (lamp.shaft <= 0 || facing < 0.1F)
			continue;
		// From the opening (a hearth's from the top of its door, the cathedral's from the middle of its tall one) down to
		// where the light lies on the ground in front of it.
		const Vec foot = FloorToWorld(lamp.x, lamp.y);
		const Vec from = foot - Vec { 0, lamp.height * TileTall * (lamp.door ? 0.55F : 1.F) };
		const Vec to = foot + FloorToWorld(lamp.outX / facing, lamp.outY / facing) * (lamp.shaftLength * reachBy);
		const Vec along = to - from;
		const float length = Length(along);
		if (length < 8 || OutOfView(from + along * 0.5F, length * 0.5F + 80))
			continue;
		const Vec side = Vec { -along.y, along.x } * (1 / length);
		const float half0 = 6 + 22 * lamp.size;
		const float half1 = half0 + std::min(48.F, 0.33F * length);
		const Rgb colour = LampColour(lamp);
		const float alpha = peak * lamp.shaft * std::min(lamp.strength, 1.6F);
		constexpr int Along = 10;
		constexpr int Across = 12;
		const int first = static_cast<int>(batch.vertices.size());
		for (int a = 0; a <= Along; a++) {
			const float u = static_cast<float>(a) / Along;
			const float half = half0 + (half1 - half0) * u;
			// It starts just outside the opening and is brightest there.
			const float start = std::clamp(u / 0.12F, 0.F, 1.F);
			const float lengthwise = start * start * (3 - 2 * start) * (1 - u);
			for (int b = 0; b <= Across; b++) {
				const float v = -1 + 2 * static_cast<float>(b) / Across;
				const float edge = 1 - std::abs(v);
				const float streaks = 0.72F + 0.28F * std::cos(v * 7.F + 0.8F) * std::cos(v * 2.3F - 0.4F);
				batch.add(ToScreen(from + along * u + side * (v * half)), colour, alpha * lengthwise * edge * std::sqrt(edge) * streaks);
			}
		}
		for (int a = 0; a < Along; a++) {
			for (int b = 0; b < Across; b++) {
				const int corner = first + a * (Across + 1) + b;
				batch.tri(corner, corner + Across + 1, corner + 1);
				batch.tri(corner + 1, corner + Across + 1, corner + Across + 2);
			}
		}
	}
}

/** @brief A lit opening in a wall, for the light it lays on the ground and mirrors in water: how wide, from what height to what. */
struct Opening {
	bool doorway;
	/** @brief Half its width along the wall, and its bottom and top over the ground, in tiles. */
	float halfWide;
	float bottom;
	float top;
};

/** @brief The opening a lamp shines out of (a lamp hanging free on a wall is not one). */
std::optional<Opening> OpeningOf(const hd::light::Lamp &lamp)
{
	const bool aimed = std::hypot(lamp.outX, lamp.outY) > 0.1F;
	if (lamp.window)
		return Opening { false, 0.2F, std::max(lamp.height - 0.3F, 0.15F), lamp.height + 0.3F };
	if (lamp.door || (aimed && lamp.size >= 0.5F))
		return Opening { true, 0.22F + 0.25F * lamp.size, 0, std::max(lamp.height + 0.25F, 1.2F) };
	return std::nullopt;
}

/**
 * @brief Each lit window and doorway in town lays its own shape of light on the ground in front of it (Curtis
 * 2026-11-29, his pick 7, after a house whose art has it painted in): the candle or fire inside, a little behind the
 * wall and above the opening, throws the opening's shape out across the ground, wider and fainter the further it
 * reaches, a window's frame and bars as darker lines across it. Wet or dry; on wet ground it shines a little more. On the
 * floor (DrawFloorShafts), so whoever stands there hides it. Not under the forge's roof, which is open on its side, and
 * not at the cathedral's doorway, whose red already pours far down the path.
 */
void DrawLightPatches(Batch &batch)
{
	if (leveltype != DTYPE_TOWN)
		return;
	const float strength = std::min(AirStrength(atmosphere::Knob::WindowLight), 3.F);
	const float peak = strength * atmosphere::Value("window_patch", 0.3F) * (1 + 0.5F * std::min(Wetness(), 1.F));
	if (peak <= 0.004F)
		return;
	// The light inside: this far behind the wall, and this far over the opening's top, in tiles.
	constexpr float Behind = 0.5F;
	constexpr float Over = 0.9F;
	// It reaches no further out than this, in tiles.
	constexpr float Farthest = 2.4F;
	std::array<hd::light::Lamp, 32> lamps;
	const int count = hd::light::Lamps(lamps.data(), static_cast<int>(lamps.size()));
	for (int i = 0; i < count; i++) {
		const hd::light::Lamp &lamp = lamps[static_cast<size_t>(i)];
		const float facing = std::hypot(lamp.outX, lamp.outY);
		// The cathedral's doorway already pours its own red light far down the path (its floor shaft).
		if (lamp.sheltered || lamp.door || facing < 0.1F)
			continue;
		const std::optional<Opening> opening = OpeningOf(lamp);
		if (!opening)
			continue;
		const float ox = lamp.outX / facing;
		const float oy = lamp.outY / facing;
		const Vec foot = FloorToWorld(lamp.x, lamp.y);
		if (OutOfView(foot + FloorToWorld(ox, oy) * 1.2F, 150))
			continue;
		// Where a height on the opening throws its light to on the ground, in tiles out from the wall.
		const float light = opening->top + Over;
		const auto outTo = [&](float h) { return std::min(Behind * h / std::max(light - h, 0.05F), Farthest); };
		const float near = outTo(opening->bottom);
		const float far = std::max(outTo(opening->top), near + 0.3F);
		// Across the patch (out of the opening's middle and edges), and down it from the wall out: a window's bar across
		// its middle and its frame down its middle are darker; each patch has soft edges all round.
		static constexpr std::array<float, 8> Across { -1.18F, -1.F, -0.1F, -0.03F, 0.03F, 0.1F, 1.F, 1.18F };
		const float barOut = opening->doorway ? -1.F : (outTo((opening->bottom + opening->top) / 2) - near) / (far - near);
		std::array<float, 14> down { -0.1F, 0.F, 0.15F, 0.3F, 0.45F, 0.6F, 0.75F, 0.9F, 1.F, 1.12F, 0, 0, 0, 0 };
		int rows = 10;
		if (barOut > 0.08F && barOut < 0.92F) {
			for (const float v : { barOut - 0.06F, barOut - 0.02F, barOut + 0.02F, barOut + 0.06F })
				down[static_cast<size_t>(rows++)] = v;
			std::sort(down.begin(), down.begin() + rows);
		}
		// Firelight on the ground: warm, the colour of the glass or the fire's glow rather than of its flame.
		const Rgb colour = Mix(LampColour(lamp), { 255, 168, 78 }, 0.55F);
		const float alpha = peak * std::min(lamp.strength, 1.6F) * (opening->doorway ? 1.15F : 1.F);
		const int first = static_cast<int>(batch.vertices.size());
		for (int r = 0; r < rows; r++) {
			const float v = down[static_cast<size_t>(r)];
			const float out = near + (far - near) * std::clamp(v, 0.F, 1.F) + (v < 0 ? v * 0.6F : 0.F) + (v > 1 ? (v - 1) * 0.8F : 0.F);
			// Wider the further out, as the light spreads from its point behind the opening.
			const float spread = (Behind + std::max(out, 0.F)) / Behind;
			// Bright near the wall, fading with the distance it has come, and soft at its near and far ends.
			const float ends = std::clamp((v + 0.1F) / 0.1F, 0.F, 1.F) * std::clamp((1.12F - v) / 0.12F, 0.F, 1.F);
			const float fade = std::pow(Behind / (Behind + std::max(out, 0.F)), 0.9F) * ends;
			const bool onBar = std::abs(v - barOut) < 0.03F;
			for (const float u : Across) {
				const float side = std::clamp((1.18F - std::abs(u)) / 0.18F, 0.F, 1.F);
				const bool onFrame = !opening->doorway && std::abs(u) < 0.05F;
				const float bars = (onBar || onFrame) ? 0.3F : 1.F;
				const float across = u * opening->halfWide * spread;
				const Vec at = foot + FloorToWorld(ox * out - oy * across, oy * out + ox * across);
				batch.add(ToScreen(at), colour, alpha * fade * side * bars);
			}
		}
		const int columns = static_cast<int>(Across.size());
		for (int r = 0; r + 1 < rows; r++) {
			for (int c = 0; c + 1 < columns; c++) {
				const int corner = first + r * columns + c;
				batch.tri(corner, corner + columns, corner + 1);
				batch.tri(corner + 1, corner + columns, corner + columns + 1);
			}
		}
	}
}

/**
 * @brief One upright patch of a light's mirror image in wet ground (DrawWetShine): the opening's shape upside down
 * under it, then a fading smear on towards the eye, as rough wet ground stretches a reflection out. Rows of it are
 * broken up where the ground is rougher or drier, and while rain falls they shiver from side to side and flicker.
 * @param top The middle of its top edge, in the world. @param across Half its width along the wall, in the world.
 * @param tall How tall the mirrored opening is, and smear how much further its streak runs on, in world pixels.
 * @param mullion How dark the bar across its middle is (a window's frame), 0 for none.
 */
void MirrorPatch(Batch &batch, Vec top, Vec across, float tall, float smear, Rgb colour, float alpha, uint32_t seed, float shimmer, float mullion)
{
	if (alpha < 0.01F || tall <= 0.5F)
		return;
	constexpr int Smears = 7;
	// Down the patch: a soft top, the opening (a bar across the middle of a window), then the streak.
	std::array<float, 8 + Smears> rows {};
	std::array<float, 8 + Smears> shares {};
	const std::array<float, 8> opening { -0.14F, 0.F, 0.25F, 0.43F, 0.5F, 0.57F, 0.75F, 1.F };
	int count = 0;
	for (const float v : opening) {
		rows[count] = v * tall;
		shares[count] = v < 0 ? 0.F : (std::abs(v - 0.5F) < 0.01F ? 1 - mullion : 1.F);
		count++;
	}
	for (int k = 1; k <= Smears; k++) {
		const float f = static_cast<float>(k) / Smears;
		rows[count] = tall + f * smear;
		shares[count] = 0.8F * std::pow(1 - f, 1.6F);
		count++;
	}
	// Across: soft sides, a little wider down the streak.
	constexpr std::array<float, 7> Columns { -1.35F, -0.9F, -0.45F, 0.F, 0.45F, 0.9F, 1.35F };
	constexpr std::array<float, 7> Edges { 0.F, 0.75F, 1.F, 1.F, 1.F, 0.75F, 0.F };
	const float length = std::max(tall + smear, 1.F);
	const Vec side = Length(across) > 0.01F ? across * (1 / Length(across)) : Vec { 1, 0 };
	const float halfWide = Length(across);
	const int first = static_cast<int>(batch.vertices.size());
	for (int r = 0; r < count; r++) {
		const float down = rows[static_cast<size_t>(r)];
		const float spread = 1 + 0.4F * std::max(down - tall, 0.F) / length;
		// Rain on the water: each row shivers sideways and flickers.
		const float flicker = SmoothNoise(seed ^ 0x9E3779B9U, AmbientTime * 0.004F + static_cast<float>(r) * 1.7F);
		const float sway = (SmoothNoise(seed ^ 0x85EBCA6BU, AmbientTime * 0.006F + static_cast<float>(r) * 2.3F) - 0.5F) * shimmer * halfWide * 0.9F;
		const float rowAlpha = alpha * shares[static_cast<size_t>(r)] * (1 - shimmer * 0.45F * flicker);
		for (size_t c = 0; c < Columns.size(); c++) {
			// The ground is no mirror: only where water stands in a hollow does the image show, in a few broken pieces; the
			// rest of the ground is only damp (Curtis 2026-11-29, his pick 9).
			const float water = 0.7F * SmoothNoise(seed, static_cast<float>(r) * 1.1F + static_cast<float>(c) * 0.12F) + 0.3F * SmoothNoise(seed + static_cast<uint32_t>(c) * 7919U, static_cast<float>(r) * 0.6F);
			const float puddle = std::clamp((water - 0.47F) / 0.22F, 0.F, 1.F);
			const Vec at = top + across * (Columns[c] * spread) + side * sway + Vec { 0, down };
			batch.add(ToScreen(at), colour, rowAlpha * Edges[c] * puddle * puddle * (3 - 2 * puddle));
		}
	}
	const int across5 = static_cast<int>(Columns.size());
	for (int r = 0; r + 1 < count; r++) {
		for (int c = 0; c + 1 < across5; c++) {
			const int corner = first + r * across5 + c;
			batch.tri(corner, corner + across5, corner + 1);
			batch.tri(corner + 1, corner + across5, corner + across5 + 1);
		}
	}
}

/**
 * @brief Wet ground mirrors the lights by it (ideas 23 and 14, redone after Curtis's 2026-11-28 look: "it should look
 * appropriate to each portal/window that is casting it - real"). Seen from above, a light's image in water lies
 * straight down from it, as far under the ground as the light is over it: so a lit window shows as its own shape
 * upside down at the foot of its wall, panes and frame and all, a doorway as a tall patch of firelight, a lamp as a
 * small bright mark; rough wet ground then smears each image on towards the eye. Its brightest glints shiver while
 * rain falls on it. Nothing shines where a roof keeps the ground dry (Griswold's forge). All of it lies on the floor
 * (DrawFloorShafts), so whoever stands there hides it.
 */
void DrawWetShine(Batch &batch)
{
	const float wet = Wetness() * atmosphere::Value("wet_shine", 1.F);
	if (wet <= 0.01F)
		return;
	std::array<hd::light::Lamp, 32> lamps;
	const int count = hd::light::Lamps(lamps.data(), static_cast<int>(lamps.size()));
	const float raining = weather::Current().strength;
	const float shimmer = std::clamp(raining * 1.5F, 0.F, 1.F);
	const float mirror = atmosphere::Value("wet_mirror", 0.35F);
	constexpr int Glints = 10;
	for (int i = 0; i < count; i++) {
		const hd::light::Lamp &lamp = lamps[static_cast<size_t>(i)];
		if (lamp.sheltered)
			continue;
		const Vec foot = FloorToWorld(lamp.x, lamp.y);
		if (OutOfView(foot + Vec { 0, 50 }, 140))
			continue;
		const float facing = std::hypot(lamp.outX, lamp.outY);
		const bool aimed = facing > 0.1F;
		// Along the wall it is in (a lamp hanging free: across the screen).
		const Vec along = aimed ? FloorToWorld(-lamp.outY / facing, lamp.outX / facing) : Vec { 32, 0 };
		const Vec alongUnit = along * (1 / std::max(Length(along), 0.01F));
		// The opening the light comes out of: how wide (in tiles along the wall) and from what height to what height.
		const bool doorway = lamp.door || (aimed && !lamp.window && lamp.size >= 0.5F);
		float halfWide;
		float bottom;
		float top;
		if (lamp.window) {
			halfWide = 0.2F;
			bottom = std::max(lamp.height - 0.3F, 0.15F);
			top = lamp.height + 0.3F;
		} else if (doorway) {
			halfWide = 0.22F + 0.25F * lamp.size;
			bottom = 0;
			top = std::max(lamp.height + 0.25F, 1.2F);
		} else {
			halfWide = 0.05F + 0.08F * lamp.size;
			bottom = std::max(lamp.height - 0.12F, 0.F);
			top = lamp.height + 0.12F;
		}
		const float tall = (top - bottom) * TileTall;
		// Rough wet ground drags the image out into a long glossy streak towards the eye, a big opening's less so (his pick 8).
		const float smear = doorway ? tall * 1.2F : std::max(tall * 1.9F, 60.F);
		// In water the light shows as the flame or glass itself, deeper and warmer than the glow it casts.
		const Rgb glow = LampColour(lamp);
		const Rgb colour { glow.r, static_cast<uint8_t>(glow.g * 0.8F), static_cast<uint8_t>(glow.b * 0.55F) };
		const float power = wet * mirror * std::min(lamp.strength, 1.6F);
		const Vec patchTop = foot + Vec { 0, bottom * TileTall };
		const uint32_t seed = ((static_cast<uint32_t>(lamp.x * 16) * 73856093U) ^ (static_cast<uint32_t>(lamp.y * 16) * 19349663U)) | 1;
		const Vec half = along * halfWide;
		if (lamp.window) {
			// Two panes side by side with the frame between them, each with a bar across: four panes of glass.
			const Vec pane = half * 0.42F;
			MirrorPatch(batch, patchTop - half * 0.5F, pane, tall, smear, colour, power, seed, shimmer, 0.65F);
			MirrorPatch(batch, patchTop + half * 0.5F, pane, tall, smear, colour, power, seed * 3U + 1, shimmer, 0.65F);
		} else {
			MirrorPatch(batch, patchTop, half * 0.8F, tall, smear, colour, power * (doorway ? 0.8F : 1.4F), seed, shimmer, 0);
		}
		// Where rain lands on the image, the light's own colour catches in bright little glints.
		if (shimmer <= 0.02F)
			continue;
		const Rgb spark = Mix(colour, { 255, 250, 235 }, 0.4F);
		uint32_t glintSeed = seed;
		for (int k = 0; k < Glints; k++) {
			const float down = SeededRandom(glintSeed) * (tall + smear * 0.6F);
			const float side = (SeededRandom(glintSeed) * 2 - 1) * Length(half);
			const float life = SmoothNoise(glintSeed, AmbientTime * 0.012F);
			const float alpha = power * shimmer * std::max(life - 0.55F, 0.F) * 2.2F;
			if (alpha < 0.01F)
				continue;
			const Vec centre = patchTop + alongUnit * side + Vec { 0, down };
			const Vec lie { 2.5F + 2 * life, 0 };
			SoftLine(batch, centre - lie, centre + lie, 2.2F, spark, spark, alpha, alpha);
		}
	}
}

void DrawWeather()
{
	const weather::State &w = weather::Current();
	const bool snow = w.kind == weather::Kind::Snow;
	auto quad = [&](Batch &batch, Rgb colour, float alpha) {
		const int a = batch.add({ 0, 0 }, colour, alpha);
		const int b = batch.add({ WeatherSize.x, 0 }, colour, alpha);
		const int c = batch.add({ WeatherSize.x, WeatherSize.y }, colour, alpha);
		const int d = batch.add({ 0, WeatherSize.y }, colour, alpha);
		batch.tri(a, b, c);
		batch.tri(a, c, d);
	};
	// With the HD light the rain darkens the sky's own light. Without it, a cold cast over the town stands in.
	const bool skyLit = AirLit && atmosphere::Strength(atmosphere::Knob::RainSky) > 0;
	if (w.strength > 0 && WeatherSize.x > 0) {
		if (snow) {
			quad(Dark, { 70, 80, 100 }, 0.12F * w.strength);
		} else if (!skyLit) {
			quad(Dark, { 14, 22, 40 }, 0.3F * w.strength);
		} else {
			// The air full of water: the far dark lifts a touch towards grey.
			const std::array<float, 3> veil = atmosphere::Colour("rain_veil_colour", { 0.30F, 0.35F, 0.43F });
			quad(Dark, { static_cast<uint8_t>(255 * veil[0]), static_cast<uint8_t>(255 * veil[1]), static_cast<uint8_t>(255 * veil[2]) }, atmosphere::Value("rain_veil", 0.05F) * w.strength);
		}
	}
	// Lightning lights the drops in the air too.
	const float strike = 1 + 2.5F * w.flash * atmosphere::Strength(atmosphere::Knob::Lightning);
	const float seen = atmosphere::Value("rain_alpha", 1.F);
	const std::array<float, 3> tint = atmosphere::Colour("rain_colour", { 0.74F, 0.82F, 0.95F });
	for (const Drop &drop : Drops) {
		const Vec at = drop.pos - Vec { 0, drop.z };
		if (drop.snow) {
			SoftDisc(Glowing, at, drop.size, { 235, 240, 255 }, 0.5F, false);
			continue;
		}
		// A short streak back up along its fall: as long as the eye smears it, longer for the ones close by.
		const float smear = 0.012F + 0.012F * drop.depth;
		const Vec tail = at - Vec { drop.vx, -drop.vz } * smear;
		// It is seen by the light in the air it falls through (the light on the ground behind it on screen): warm and
		// bright in a lamp's pool, a dull grey under the open sky, all but gone in the dark.
		const hd::light::Rgb light = RainLight(at);
		const float lit = std::min(BrightnessOf(light), 1.3F);
		const float fade = std::min(drop.age / 70.F, 1.F);
		const float alpha = std::min((0.09F + 0.32F * lit) * strike, 0.8F) * drop.bright * fade * seen * (1 - 0.5F * drop.depth);
		const Rgb colour = InLight(tint, light);
		// Blended straight on, as the splashes are: rain with nothing else glowing needs no glow pass at all.
		SoftLine(Standing, at, tail, drop.size, colour, colour, alpha, alpha * 0.2F);
	}
	// The splashes are blended straight on, with no bloom (which made stars of them). They are not cut away behind
	// what stands on the floor: that mask is worked out pixel by pixel wherever floor effects are drawn, and rain
	// falls over the whole view.
	for (const Splash &splash : Splashes) {
		const float t = splash.age / splash.life;
		const float alpha = splash.alpha * seen * (1 - t);
		uint32_t seed = splash.seed;
		if (splash.ring) {
			SoftRing(Standing, splash.pos, 1 + (RainRingReach - 1) * t, 1.2F, splash.colour, alpha, 0, seed);
			continue;
		}
		// The drop bursts where it lands, then two or three droplets hop out and fall back.
		if (t < 0.4F)
			Fleck(Standing, splash.pos - Vec { 0, 0.5F }, 1.6F, splash.colour, alpha * (1 - t / 0.4F));
		const int droplets = 2 + static_cast<int>(SeededRandom(seed) * 2);
		for (int k = 0; k < droplets; k++) {
			const float angle = 2 * Pi * SeededRandom(seed);
			const float reach = (2.5F + 3.5F * SeededRandom(seed)) * t;
			const float hop = (3 + 4 * SeededRandom(seed)) * 4 * t * (1 - t);
			Fleck(Standing, splash.pos + Vec { std::cos(angle) * reach, std::sin(angle) * reach * 0.5F - hop }, 0.9F, splash.colour, alpha);
		}
	}
}

/** @brief Render targets for the glowing layer and its blurred copies; remade when the size or renderer changes. */
struct Targets {
	SDL_Renderer *renderer = nullptr;
	Size size;
	SDL_Texture *full = nullptr;
	SDL_Texture *half = nullptr;
	SDL_Texture *quarter = nullptr;
	SDL_Texture *eighth = nullptr;
	/** @brief The dark shapes lying on the floor, cut out before they're blended onto the world. */
	SDL_Texture *ground = nullptr;
	/** @brief Opaque where something stands on the floor; drawn over the floor shapes, it cuts them away there. */
	SDL_Texture *mask = nullptr;
	/** @brief The heroes standing in front of a portal, drawn again over it. */
	SDL_Texture *front = nullptr;
	/** @brief Idea 66: what shows in the stream's water, in game pixels (its top left part is used when zoomed in). */
	SDL_Texture *water = nullptr;

	void release()
	{
		for (SDL_Texture *texture : { full, half, quarter, eighth, ground, mask, front, water }) {
			if (texture != nullptr)
				SDL_DestroyTexture(texture);
		}
		full = half = quarter = eighth = ground = mask = front = water = nullptr;
	}

	bool ensure(SDL_Renderer *wanted, Size wantedSize)
	{
		if (wanted == renderer && wantedSize == size && full != nullptr)
			return true;
		if (wanted == renderer)
			release();
		renderer = wanted;
		size = wantedSize;
		full = half = quarter = eighth = ground = mask = front = water = nullptr;
		if (!SDL_RenderTargetSupported(renderer))
			return false;
		auto make = [&](int divisor) {
			SDL_Texture *texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_TARGET, std::max(size.width / divisor, 1), std::max(size.height / divisor, 1));
			if (texture != nullptr) {
				SDL_SetTextureScaleMode(texture, SDL_ScaleModeLinear);
			}
			return texture;
		};
		full = make(1);
		half = make(2);
		quarter = make(4);
		eighth = make(8);
		if (full == nullptr || half == nullptr || quarter == nullptr || eighth == nullptr) {
			release();
			return false;
		}
		// The cut-out keeps what's under the mask in proportion to how see-through the mask is. Without custom blend
		// modes the floor shapes go over everything, as the rest of the effects do.
		const SDL_BlendMode cutout = SDL_ComposeCustomBlendMode(SDL_BLENDFACTOR_ZERO, SDL_BLENDFACTOR_ONE_MINUS_SRC_ALPHA, SDL_BLENDOPERATION_ADD,
		    SDL_BLENDFACTOR_ZERO, SDL_BLENDFACTOR_ONE_MINUS_SRC_ALPHA, SDL_BLENDOPERATION_ADD);
		mask = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STREAMING, size.width, size.height);
		ground = make(1);
		if (mask == nullptr || ground == nullptr || SDL_SetTextureBlendMode(mask, cutout) != 0 || SDL_SetTextureBlendMode(ground, SDL_BLENDMODE_BLEND) != 0) {
			if (mask != nullptr)
				SDL_DestroyTexture(mask);
			if (ground != nullptr)
				SDL_DestroyTexture(ground);
			mask = ground = nullptr;
		}
		front = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STREAMING, size.width, size.height);
		if (front != nullptr && SDL_SetTextureBlendMode(front, SDL_BLENDMODE_BLEND) != 0) {
			SDL_DestroyTexture(front);
			front = nullptr;
		}
		water = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STREAMING, size.width, size.height);
		if (water != nullptr && (SDL_SetTextureBlendMode(water, SDL_BLENDMODE_ADD) != 0 || SDL_SetTextureScaleMode(water, SDL_ScaleModeLinear) != 0)) {
			SDL_DestroyTexture(water);
			water = nullptr;
		}
		return true;
	}
};

Targets Layer;

/** @brief How high the band of sky over the far view of the town is, in screens. */
constexpr float LensSkyBand = 0.5F;

/**
 * @brief The world as a picture of its own. The water on the screen (RenderLens) bends the town behind it as water on a
 * window does, and SDL can't read back what it has drawn to the window. So while there is water, the world and its effects
 * are drawn into this picture (BeginScene), which is then copied to the window whole (EndScene) and looked through by
 * the water.
 */
struct SceneTargets {
	SDL_Renderer *renderer = nullptr;
	/** @brief The world, the window's pixels one for one. Without alpha: whatever was blended into it, it is solid. */
	SDL_Texture *full = nullptr;
	/**
	 * @brief The same at a quarter and an eighth of the size, each made from the one before. The water looks through one
	 * of them (lens_blur): along its edges it squeezes a wide strip of the picture into a narrow one, and the full
	 * picture squeezed that far would glitter as the view moves. (It is also a little out of focus, as water's view is.)
	 */
	SDL_Texture *quarter = nullptr;
	SDL_Texture *eighth = nullptr;
	/**
	 * @brief What is bright in the town, at a sixteenth of the size: the picture times itself, which leaves the lamps and
	 * the lit windows and all but loses the dark ground between them.
	 */
	SDL_Texture *lamps = nullptr;
	/**
	 * @brief The town from far off: its lights at a thirty-second of the size, under a band of the night sky half as
	 * high again (LensSkyBand). Water gathers its light from this: every piece of it shows, small and upside down, the
	 * same view of what lies far round, so the sky lies along the lower edge of every drop and the lamps glint in each.
	 */
	SDL_Texture *far = nullptr;
	int width = 0;
	int height = 0;
	/** @brief The window's scale from the UI's pixels to its own, which the picture is drawn at. */
	float scaleX = 1;
	float scaleY = 1;
	/** @brief The world is being drawn into the picture right now. */
	bool open = false;
	/** @brief The picture holds this frame's world. */
	bool fresh = false;

	void release()
	{
		for (SDL_Texture *texture : { full, quarter, eighth, lamps, far }) {
			if (texture != nullptr)
				SDL_DestroyTexture(texture);
		}
		full = quarter = eighth = lamps = far = nullptr;
	}

	bool ensure(SDL_Renderer *wanted, int wantedWidth, int wantedHeight)
	{
		// (Asked again for a size it couldn't be made at, it isn't tried again every frame.)
		if (wanted == renderer && wantedWidth == width && wantedHeight == height)
			return full != nullptr;
		if (wanted == renderer)
			release();
		renderer = wanted;
		width = wantedWidth;
		height = wantedHeight;
		full = quarter = eighth = lamps = far = nullptr; // (Another renderer's went with it.)
		SDL_RendererInfo info;
		if (width <= 0 || height <= 0 || !SDL_RenderTargetSupported(renderer) || SDL_GetRendererInfo(renderer, &info) != 0)
			return false;
		if ((info.max_texture_width > 0 && width > info.max_texture_width) || (info.max_texture_height > 0 && height > info.max_texture_height))
			return false;
		const auto make = [&](int divisor, float tall = 1) {
			SDL_Texture *texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGB888, SDL_TEXTUREACCESS_TARGET, std::max(width / divisor, 1), std::max(static_cast<int>(static_cast<float>(height / divisor) * tall), 1));
			if (texture != nullptr)
				SDL_SetTextureScaleMode(texture, SDL_ScaleModeLinear);
			return texture;
		};
		full = make(1);
		quarter = make(4);
		eighth = make(8);
		lamps = make(16);
		far = make(32, 1 + LensSkyBand);
		if (full == nullptr || quarter == nullptr || eighth == nullptr || lamps == nullptr || far == nullptr) {
			release();
			return false;
		}
		return true;
	}
};

SceneTargets Scene;
/** @brief The effects' pixels to the UI's, as the last frame's effects were drawn (Render's toLogical). */
float SceneToLogical = 1;

/**
 * @brief After drawing into a texture of the effects' own: back to where the world is being drawn, the window or the
 * world's picture (which, unlike the window, doesn't take its scale back by itself).
 */
void WorldTarget(SDL_Renderer *renderer)
{
	if (!Scene.open) {
		SDL_SetRenderTarget(renderer, nullptr);
		return;
	}
	SDL_SetRenderTarget(renderer, Scene.full);
	SDL_RenderSetScale(renderer, Scene.scaleX, Scene.scaleY);
}

void Submit(SDL_Renderer *renderer, Batch &batch, float scale)
{
	if (batch.indices.empty())
		return;
	if (scale != 1) {
		for (SDL_Vertex &v : batch.vertices) {
			v.position.x *= scale;
			v.position.y *= scale;
		}
	}
	SDL_RenderGeometry(renderer, nullptr, batch.vertices.data(), static_cast<int>(batch.vertices.size()), batch.indices.data(), static_cast<int>(batch.indices.size()));
}

uint32_t LastTicks = 0;

/**
 * @brief Fills the mask where the world differs from its bare floor, over the floor shapes' bounds; that's where walls,
 * objects, items and characters stand. Returns the bounds, or nothing when the floor shapes can't be cut out this frame.
 */
std::optional<SDL_Rect> FillFloorMask(Size worldSize)
{
	if (!FloorFresh || FloorSurface == nullptr || Layer.mask == nullptr)
		return std::nullopt;
	const Surface world = WorldBackBuffer();
	if (world.w() != FloorSurface->w || world.h() != FloorSurface->h || world.w() != worldSize.width || world.h() != worldSize.height)
		return std::nullopt;
	float x0 = static_cast<float>(worldSize.width);
	float y0 = static_cast<float>(worldSize.height);
	float x1 = 0;
	float y1 = 0;
	for (const Batch *batch : { &Ground, &GroundDark }) {
		for (const SDL_Vertex &v : batch->vertices) {
			x0 = std::min(x0, v.position.x);
			y0 = std::min(y0, v.position.y);
			x1 = std::max(x1, v.position.x);
			y1 = std::max(y1, v.position.y);
		}
	}
	x0 = std::max(x0, 0.F);
	y0 = std::max(y0, 0.F);
	SDL_Rect rect;
	rect.x = std::clamp(static_cast<int>(x0) - 1, 0, worldSize.width);
	rect.y = std::clamp(static_cast<int>(y0) - 1, 0, worldSize.height);
	rect.w = std::clamp(static_cast<int>(x1) + 2, 0, worldSize.width) - rect.x;
	rect.h = std::clamp(static_cast<int>(y1) + 2, 0, worldSize.height) - rect.y;
	if (rect.w <= 0 || rect.h <= 0)
		return std::nullopt;
	// Only the blocks something on the floor is drawn over need the mask: blood and soot spread over the whole view
	// made the box round them as big as the view, millions of pixels a frame (Curtis 2026-11-13: long fights slowed the
	// game). Elsewhere the mask is left as it is: it cuts away only what the floor effects drew, and there they drew none.
	constexpr int Block = 16;
	const int blocksAcross = (rect.w + Block - 1) / Block;
	const int blocksDown = (rect.h + Block - 1) / Block;
	static std::vector<uint8_t> needed;
	needed.assign(static_cast<size_t>(blocksAcross) * blocksDown, 0);
	for (const Batch *batch : { &Ground, &GroundDark }) {
		for (size_t i = 0; i + 2 < batch->indices.size(); i += 3) {
			float tx0 = std::numeric_limits<float>::max();
			float ty0 = std::numeric_limits<float>::max();
			float tx1 = std::numeric_limits<float>::lowest();
			float ty1 = std::numeric_limits<float>::lowest();
			for (size_t k = 0; k < 3; k++) {
				const SDL_FPoint &at = batch->vertices[static_cast<size_t>(batch->indices[i + k])].position;
				tx0 = std::min(tx0, at.x);
				ty0 = std::min(ty0, at.y);
				tx1 = std::max(tx1, at.x);
				ty1 = std::max(ty1, at.y);
			}
			const int bx0 = std::clamp((static_cast<int>(tx0) - 1 - rect.x) / Block, 0, blocksAcross - 1);
			const int by0 = std::clamp((static_cast<int>(ty0) - 1 - rect.y) / Block, 0, blocksDown - 1);
			const int bx1 = std::clamp((static_cast<int>(tx1) + 2 - rect.x) / Block, 0, blocksAcross - 1);
			const int by1 = std::clamp((static_cast<int>(ty1) + 2 - rect.y) / Block, 0, blocksDown - 1);
			if (tx1 < static_cast<float>(rect.x) || ty1 < static_cast<float>(rect.y))
				continue;
			for (int by = by0; by <= by1; by++)
				std::fill_n(&needed[static_cast<size_t>(by) * blocksAcross + bx0], bx1 - bx0 + 1, uint8_t { 1 });
		}
	}
	// Shadows are painted into the sprites in colour 0, so a pixel of colour 0 over the floor is a shadow lying on it,
	// not something standing on it: the floor effects show through those. But shade on a sprite also darkens some of
	// its own pixels to colour 0, and some of a sprite's pixels happen to match the floor under them, so a pixel like
	// that with the sprite close on both sides is filled in as solid.
	// A lava lake fills the whole frame with floor glow, so this runs over millions of pixels: the solid flags sit in
	// rows padded with 3 empty pixels on every side, which keeps every neighbour lookup in bounds and the loops free of
	// branches (Curtis 2026-10-19: lava levels slowed the game).
	constexpr int Reach = 3;
	// A covered pixel is black with full alpha, in the mask's byte order.
	constexpr uint8_t CoveredBytes[4] = { 0, 0, 0, 255 };
	uint32_t covered;
	std::memcpy(&covered, CoveredBytes, sizeof(covered));
	const int stride = rect.w + 2 * Reach;
	// Every flag a needed block looks at is worked out below, so only the padding round the edges is cleared.
	static std::vector<uint8_t> padded;
	padded.resize(static_cast<size_t>(stride) * (rect.h + 2 * Reach));
	std::fill_n(padded.begin(), static_cast<size_t>(stride) * Reach, uint8_t { 0 });
	std::fill_n(padded.end() - static_cast<ptrdiff_t>(stride) * Reach, static_cast<size_t>(stride) * Reach, uint8_t { 0 });
	for (int y = 0; y < rect.h; y++) {
		uint8_t *line = &padded[static_cast<size_t>(y + Reach) * stride];
		std::fill_n(line, Reach, uint8_t { 0 });
		std::fill_n(line + Reach + rect.w, Reach, uint8_t { 0 });
	}
	const auto row = [&](int y) { return &padded[(static_cast<size_t>(y + Reach) * stride) + Reach]; };
	// Runs of needed blocks along a row of blocks: [first pixel, past the last).
	const auto forRuns = [&](int by, int grow, auto &&work) {
		const uint8_t *flags = &needed[static_cast<size_t>(by) * blocksAcross];
		for (int bx = 0; bx < blocksAcross;) {
			if (flags[bx] == 0) {
				bx++;
				continue;
			}
			const int first = bx;
			while (bx < blocksAcross && flags[bx] != 0)
				bx++;
			work(std::max(first * Block - grow, -grow), std::min(bx * Block + grow, rect.w + grow));
		}
	};
	for (int by = 0; by < blocksDown; by++) {
		// The solid flags round a needed block too, as far as its edge pixels look.
		const int top = std::max(by * Block - Reach, 0);
		const int bottom = std::min((by + 1) * Block + Reach, rect.h);
		for (int y = top; y < bottom; y++) {
			const uint8_t *now = world.at(rect.x, rect.y + y);
			const uint8_t *bare = static_cast<const uint8_t *>(FloorSurface->pixels) + static_cast<ptrdiff_t>(rect.y + y) * FloorSurface->pitch + rect.x;
			uint8_t *solid = row(y);
			forRuns(by, Reach, [&](int from, int to) {
				for (int x = std::max(from, 0); x < std::min(to, rect.w); x++)
					solid[x] = static_cast<uint8_t>(static_cast<int>(now[x] != bare[x]) & static_cast<int>(now[x] != 0));
			});
		}
	}
	// The mask goes up a band of blocks at a time, as wide as that band's needed blocks.
	bool locked = false;
	for (int by = 0; by < blocksDown; by++) {
		int spanFrom = rect.w;
		int spanTo = 0;
		forRuns(by, 0, [&](int from, int to) {
			spanFrom = std::min(spanFrom, from);
			spanTo = std::max(spanTo, std::min(to, rect.w));
		});
		if (spanTo <= spanFrom)
			continue;
		const int bottom = std::min((by + 1) * Block, rect.h);
		const SDL_Rect band { rect.x + spanFrom, rect.y + by * Block, spanTo - spanFrom, bottom - by * Block };
		void *bandPixels;
		int pitch;
		if (SDL_LockTexture(Layer.mask, &band, &bandPixels, &pitch) != 0)
			continue;
		locked = true;
		for (int y = by * Block; y < bottom; y++) {
			const uint8_t *s = row(y);
			const uint8_t *up1 = row(y - 1);
			const uint8_t *up2 = row(y - 2);
			const uint8_t *up3 = row(y - 3);
			const uint8_t *down1 = row(y + 1);
			const uint8_t *down2 = row(y + 2);
			const uint8_t *down3 = row(y + 3);
			auto *out = reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(bandPixels) + static_cast<ptrdiff_t>(y - by * Block) * pitch);
			forRuns(by, 0, [&](int from, int to) {
				for (int x = from; x < std::min(to, rect.w); x++) {
					const uint32_t across = static_cast<uint32_t>((s[x - 1] | s[x - 2] | s[x - 3]) & (s[x + 1] | s[x + 2] | s[x + 3]));
					const uint32_t upDown = static_cast<uint32_t>((up1[x] | up2[x] | up3[x]) & (down1[x] | down2[x] | down3[x]));
					out[x - spanFrom] = (s[x] | across | upDown) * covered;
				}
			});
		}
		SDL_UnlockTexture(Layer.mask);
	}
	if (!locked)
		return std::nullopt;
	return rect;
}

/** @brief Glowing shapes, with bloom: they add up on black, then go on with ever smaller, blurrier copies. */
/** @brief The part of `whole` a batch's shapes lie in, `pad` pixels wider all round. */
SDL_Rect BoundsOf(const Batch &batch, const SDL_Rect &whole, int pad)
{
	float left = static_cast<float>(whole.w);
	float top = static_cast<float>(whole.h);
	float right = 0;
	float bottom = 0;
	for (const SDL_Vertex &v : batch.vertices) {
		left = std::min(left, v.position.x);
		top = std::min(top, v.position.y);
		right = std::max(right, v.position.x);
		bottom = std::max(bottom, v.position.y);
	}
	const int x0 = std::clamp(static_cast<int>(std::floor(left)) - pad, 0, whole.w);
	const int y0 = std::clamp(static_cast<int>(std::floor(top)) - pad, 0, whole.h);
	const int x1 = std::clamp(static_cast<int>(std::ceil(right)) + pad, x0, whole.w);
	const int y1 = std::clamp(static_cast<int>(std::ceil(bottom)) + pad, y0, whole.h);
	return { x0, y0, x1 - x0, y1 - y0 };
}

void SubmitGlow(SDL_Renderer *renderer, Batch &batch)
{
	SDL_SetRenderTarget(renderer, Layer.full);
	SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
	SDL_RenderClear(renderer);
	SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_ADD);
	Submit(renderer, batch, 1);
	SDL_SetTextureBlendMode(Layer.full, SDL_BLENDMODE_NONE);
	SDL_SetTextureBlendMode(Layer.half, SDL_BLENDMODE_NONE);
	SDL_SetTextureBlendMode(Layer.quarter, SDL_BLENDMODE_NONE);
	SDL_SetRenderTarget(renderer, Layer.half);
	SDL_RenderCopy(renderer, Layer.full, nullptr, nullptr);
	SDL_SetRenderTarget(renderer, Layer.quarter);
	SDL_RenderCopy(renderer, Layer.half, nullptr, nullptr);
	SDL_SetRenderTarget(renderer, Layer.eighth);
	SDL_RenderCopy(renderer, Layer.quarter, nullptr, nullptr);
	WorldTarget(renderer);

	const float bloom = std::clamp(Intensity(), 0.F, 1.5F);
	SDL_SetTextureBlendMode(Layer.full, SDL_BLENDMODE_ADD);
	SDL_RenderCopy(renderer, Layer.full, nullptr, nullptr);
	SDL_SetTextureBlendMode(Layer.quarter, SDL_BLENDMODE_ADD);
	SDL_SetTextureAlphaMod(Layer.quarter, static_cast<uint8_t>(std::min(255.F, 170 * bloom)));
	SDL_RenderCopy(renderer, Layer.quarter, nullptr, nullptr);
	SDL_SetTextureBlendMode(Layer.eighth, SDL_BLENDMODE_ADD);
	SDL_SetTextureAlphaMod(Layer.eighth, static_cast<uint8_t>(std::min(255.F, 200 * bloom)));
	SDL_RenderCopy(renderer, Layer.eighth, nullptr, nullptr);
	SDL_SetTextureAlphaMod(Layer.quarter, 255);
	SDL_SetTextureAlphaMod(Layer.eighth, 255);
}

/**
 * @brief Draws the heroes and monsters standing in front of a portal or a flame again, over it: their pixels as the
 * world shows them, wherever their sprites were drawn. Only around the portals and those flames, as nothing of them is
 * drawn anywhere else.
 */
void DrawFront(SDL_Renderer *renderer, Size worldSize, float toLogical)
{
	if (!FrontFresh || !FrontUsed || FrontSurface == nullptr || Layer.front == nullptr)
		return;
	const Surface world = WorldBackBuffer();
	if (world.w() != FrontSurface->w || world.h() != FrontSurface->h || world.w() != worldSize.width || world.h() != worldSize.height)
		return;
	// Each area by itself: one box round two heroes at either side of the screen would cover most of it.
	// Round a portal everything in front of it covers it, walls too; round a flame only the heroes and monsters do (a
	// wall in front of a portal can stand behind a torch).
	const auto around = [&](Vec min, Vec max, float side, float up, float down, bool pieces) {
		const Vec from = ToScreen(min);
		const Vec to = ToScreen(max);
		SDL_Rect rect;
		rect.x = std::clamp(static_cast<int>(from.x - side * CameraScale), 0, worldSize.width);
		rect.y = std::clamp(static_cast<int>(from.y - up * CameraScale), 0, worldSize.height);
		rect.w = std::clamp(static_cast<int>(to.x + side * CameraScale) + 1, 0, worldSize.width) - rect.x;
		rect.h = std::clamp(static_cast<int>(to.y + down * CameraScale) + 1, 0, worldSize.height) - rect.y;
		if (rect.w <= 0 || rect.h <= 0)
			return;
		void *pixels;
		int pitch;
		if (SDL_LockTexture(Layer.front, &rect, &pixels, &pitch) != 0)
			return;
		for (int y = 0; y < rect.h; y++) {
			const uint8_t *solid = static_cast<const uint8_t *>(FrontSurface->pixels) + static_cast<ptrdiff_t>(rect.y + y) * FrontSurface->pitch + rect.x;
			const uint8_t *shown = world.at(rect.x, rect.y + y);
			uint8_t *out = static_cast<uint8_t *>(pixels) + static_cast<ptrdiff_t>(y) * pitch;
			for (int x = 0; x < rect.w; x++, out += 4) {
				const SDL_Color &c = system_palette[shown[x]];
				out[0] = c.r;
				out[1] = c.g;
				out[2] = c.b;
				out[3] = (pieces ? solid[x] != 0 : solid[x] == 255) ? 255 : 0;
			}
		}
		SDL_UnlockTexture(Layer.front);
		const SDL_FRect dest { static_cast<float>(rect.x) * toLogical, static_cast<float>(rect.y) * toLogical, static_cast<float>(rect.w) * toLogical, static_cast<float>(rect.h) * toLogical };
		SDL_RenderCopyF(renderer, Layer.front, &rect, &dest);
	};
	for (const auto &[missile, portal] : Portals)
		around(portal.pos, portal.pos, portal.red ? 150 : 120, 230, 80, true);
	for (const PortalFx &portal : ClosingPortals)
		around(portal.pos, portal.pos, portal.red ? 150 : 120, 230, 80, true);
	// Round each object's flames: their glow and bloom, and the embers and smoke rising off them.
	std::array<bool, MAXOBJECTS> done {};
	for (const Ring &glow : FrameGlows) {
		if (!FlameIsBehind(glow.flame) || done[glow.flame])
			continue;
		done[glow.flame] = true;
		Vec min = glow.pos;
		Vec max = glow.pos;
		for (const Ring &other : FrameGlows) {
			if (other.flame != glow.flame)
				continue;
			min = { std::min(min.x, other.pos.x), std::min(min.y, other.pos.y) };
			max = { std::max(max.x, other.pos.x), std::max(max.y, other.pos.y) };
		}
		around(min, max, 90, 170, 80, false);
	}
}

/**
 * @brief The air over Lazarus's red portal wavers in its heat: the world behind it drawn again a little displaced, row by
 * row, fading out at the edges. The heroes and monsters in front of it are left as they are.
 */
void DrawHeatShimmer(SDL_Renderer *renderer, Size worldSize, float toLogical)
{
	if (Layer.front == nullptr)
		return;
	const Surface world = WorldBackBuffer();
	if (world.w() != worldSize.width || world.h() != worldSize.height)
		return;
	const bool masked = FrontFresh && FrontSurface != nullptr && FrontSurface->w == world.w() && FrontSurface->h == world.h();
	for (const auto &[missile, portal] : Portals) {
		if (!portal.red || portal.age < RedPortalTearStart)
			continue;
		const float strength = std::clamp((portal.age - RedPortalTearStart) / 900.F, 0.F, 1.F) * std::clamp(Intensity(), 0.F, 1.5F);
		if (strength <= 0)
			continue;
		const Vec centre = portal.pos - Vec { 0, RedPortalLift };
		const Vec from = ToScreen(centre - Vec { RedPortalRx * 1.9F, RedPortalRy + 150 });
		const Vec to = ToScreen(centre + Vec { RedPortalRx * 1.9F, RedPortalRy * 0.6F });
		SDL_Rect rect;
		rect.x = std::clamp(static_cast<int>(from.x), 0, worldSize.width);
		rect.y = std::clamp(static_cast<int>(from.y), 0, worldSize.height);
		rect.w = std::clamp(static_cast<int>(to.x) + 1, 0, worldSize.width) - rect.x;
		rect.h = std::clamp(static_cast<int>(to.y) + 1, 0, worldSize.height) - rect.y;
		if (rect.w <= 2 || rect.h <= 2)
			continue;
		void *pixels;
		int pitch;
		if (SDL_LockTexture(Layer.front, &rect, &pixels, &pitch) != 0)
			continue;
		std::vector<float> columns(static_cast<size_t>(rect.w));
		for (int x = 0; x < rect.w; x++) {
			const float u = std::clamp((static_cast<float>(rect.x + x) - from.x) / (to.x - from.x), 0.F, 1.F);
			columns[static_cast<size_t>(x)] = std::sin(Pi * u);
		}
		const float amplitude = 3.2F * CameraScale * strength;
		const float phase = static_cast<float>(portal.seed % 89);
		for (int y = 0; y < rect.h; y++) {
			const int sy = rect.y + y;
			// Strongest in the air over its top, dying out above and toward its foot.
			const float v = (static_cast<float>(sy) - from.y) / (to.y - from.y);
			const float rows = std::clamp(v * 3, 0.F, 1.F) * std::clamp((1 - v) * 4, 0.F, 1.F);
			// The waves run up through the air, fixed to the world so they don't swim when the view moves.
			const float worldY = static_cast<float>(sy) / CameraScale + CameraOrigin.y;
			const float wave = 0.65F * std::sin(worldY * 0.13F + AmbientTime * 0.0075F + phase) + 0.35F * std::sin(worldY * 0.31F + AmbientTime * 0.0131F);
			const int dx = static_cast<int>(std::floor(wave * amplitude * rows + 0.5F));
			const uint8_t *solid = masked ? static_cast<const uint8_t *>(FrontSurface->pixels) + static_cast<ptrdiff_t>(sy) * FrontSurface->pitch : nullptr;
			uint8_t *out = static_cast<uint8_t *>(pixels) + static_cast<ptrdiff_t>(y) * pitch;
			for (int x = 0; x < rect.w; x++, out += 4) {
				const int sx = std::clamp(rect.x + x + dx, 0, world.w() - 1);
				const SDL_Color &c = system_palette[*world.at(sx, sy)];
				out[0] = c.r;
				out[1] = c.g;
				out[2] = c.b;
				const bool front = solid != nullptr && (solid[rect.x + x] != 0 || solid[sx] != 0);
				out[3] = front ? 0 : static_cast<uint8_t>(255 * rows * columns[static_cast<size_t>(x)]);
			}
		}
		SDL_UnlockTexture(Layer.front);
		const SDL_FRect dest { static_cast<float>(rect.x) * toLogical, static_cast<float>(rect.y) * toLogical, static_cast<float>(rect.w) * toLogical, static_cast<float>(rect.h) * toLogical };
		SDL_RenderCopyF(renderer, Layer.front, &rect, &dest);
	}
}

/** @brief Idea 66: how far the stream's reflections are turned up here and now (0 when off, or out of town). */
float ReflectAmount()
{
	return leveltype == DTYPE_TOWN ? std::min(AirStrength(atmosphere::Knob::Reflect), 2.F) : 0.F;
}

/** @brief Idea 66: how strongly the stream mirrors whoever stands by it here and now (0 when off, or out of town). */
float ReflectStrength()
{
	const float strength = ReflectAmount() * atmosphere::Value("reflect_alpha", 0.F);
	return strength > 0.004F ? strength : 0.F;
}

/** @brief Idea 66: whether any of the stream is in view with its reflections on. */
bool StreamInView()
{
	if (ReflectStrength() <= 0)
		return false;
	for (const Point &tile : Stream()) {
		if (!OutOfView(TileCentre(tile), 40))
			return true;
	}
	return false;
}

/** @brief Idea 66: scratch for the stream's reflections, in game pixels: where the water is, and what is added to it. */
std::vector<uint8_t> WaterWet;
/** @brief The stream's own floor as the game draws it (water and bank), in game pixels; 0 where there is none in view. */
std::vector<uint8_t> WaterBed;
/** @brief What the water gains, a pixel in four bytes (red, green, blue, 255), as worked out and then softened. */
std::vector<uint32_t> WaterAdd;
std::vector<uint32_t> WaterSoft;
/** @brief Each row's water in view last time: its first pixel and one past its last (none when the first is past it). */
std::vector<int16_t> WaterFrom;
std::vector<int16_t> WaterTo;
/** @brief Down each column: the row its water was last met in, where that run of water began, and the far bank there. */
struct WaterColumn {
	int lastRow = -2;
	int top = 0;
	float edge = 0;
	std::array<float, 3> light {};
};
std::vector<WaterColumn> WaterColumns;
/** @brief Where the view stood when the water in it was last marked, and the first and last rows that held any. */
int WaterOriginX = 0;
int WaterOriginY = 0;
int WaterFirstRow = 0;
int WaterLastRow = -1;
/** @brief The strips of the water's picture that were last sent to it, when (in ticks), and the picture they went to. */
std::array<SDL_Rect, 64> WaterSources;
size_t WaterSent = 0;
uint32_t WaterAt = 0;
SDL_Texture *WaterTexture = nullptr;
/** @brief The water is worked out afresh this often, in milliseconds, and drawn every frame: it moves slowly. */
constexpr uint32_t WaterEveryMs = 30;

/** @brief Idea 66: scratch a hero's or townsperson's picture is drawn into, to be mirrored from. */
SDL_Surface *FigureSurface = nullptr;

/**
 * @brief Idea 66: whoever stands by Tristram's stream with water in front of their feet shows in it, whole and upside
 * down from the feet, as a mirror would show them; the bank's edge shows faintly along the far side, and the open
 * water takes a little of the sky. Worked out in game pixels and only where the water is. Each hero and townsperson is
 * mirrored from their own picture, about the line they stand on, fading towards the head and sliding slowly from side
 * to side. (The first build mirrored whatever lay above the bank about the water's edge: rocks, trunks and a hero's
 * legs on the bridge came out as bright blots nobody could read, and the hero was too faint: Curtis 2026-11-14.)
 * Nothing is added where something stands in front of the water, and nothing glints (the glints were clutter, Curtis
 * 2026-11-14). It is worked out some thirty times a second and drawn every frame, held to the ground when the view
 * moves in between.
 */
void DrawReflections(SDL_Renderer *renderer, Size worldSize, float toLogical)
{
	if (!StreamSeen || Layer.water == nullptr)
		return;
	const float strength = ReflectStrength();
	const int scale = CameraScale >= 2 ? 2 : 1;
	const int gw = worldSize.width / scale;
	const int gh = worldSize.height / scale;
	if (strength <= 0 || gw < 8 || gh < 8 || gw > 16000 || gh > 16000)
		return;
	const size_t width = static_cast<size_t>(gw);
	const size_t count = width * static_cast<size_t>(gh);
	// A pixel that adds nothing: black, with the 255 that lets its colour through in full.
	constexpr uint8_t NothingBytes[4] = { 0, 0, 0, 255 };
	uint32_t nothing;
	std::memcpy(&nothing, NothingBytes, sizeof(nothing));
	if (WaterWet.size() != count || WaterFrom.size() != static_cast<size_t>(gh)) {
		WaterSent = 0;
		WaterWet.assign(count, 0);
		WaterBed.assign(count, 0);
		WaterAdd.assign(count, nothing);
		WaterSoft.assign(count, nothing);
		WaterFrom.assign(static_cast<size_t>(gh), static_cast<int16_t>(gw));
		WaterTo.assign(static_cast<size_t>(gh), 0);
		WaterLastRow = -1;
		WaterOriginX = std::numeric_limits<int>::min();
	}
	const int originX = static_cast<int>(std::lround(CameraOrigin.x));
	const int originY = static_cast<int>(std::lround(CameraOrigin.y));
	const float toScreen = static_cast<float>(scale) * toLogical;
	const auto draw = [&]() {
		for (size_t i = 0; i < WaterSent; i++) {
			const SDL_Rect &source = WaterSources[i];
			const SDL_FRect dest { static_cast<float>(source.x + WaterOriginX - originX) * toScreen, static_cast<float>(source.y + WaterOriginY - originY) * toScreen, static_cast<float>(source.w) * toScreen, static_cast<float>(source.h) * toScreen };
			SDL_RenderCopyF(renderer, Layer.water, &source, &dest);
		}
	};
	const uint32_t now = SDL_GetTicks();
	if (WaterSent > 0 && WaterTexture == Layer.water && now - WaterAt < WaterEveryMs) {
		draw();
		return;
	}
	WaterSent = 0;
	WaterTexture = Layer.water;
	// The water is marked again only when the view has moved: last time's is wiped, only where it was.
	const bool moved = originX != WaterOriginX || originY != WaterOriginY;
	WaterOriginX = originX;
	WaterOriginY = originY;
	for (int gy = 0; moved && gy < gh; gy++) {
		const int from = WaterFrom[static_cast<size_t>(gy)];
		const int to = WaterTo[static_cast<size_t>(gy)];
		if (to <= from)
			continue;
		const size_t at = static_cast<size_t>(gy) * width + static_cast<size_t>(from);
		std::memset(&WaterWet[at], 0, static_cast<size_t>(to - from));
		std::fill_n(&WaterAdd[at], static_cast<size_t>(to - from), nothing);
		WaterFrom[static_cast<size_t>(gy)] = static_cast<int16_t>(gw);
		WaterTo[static_cast<size_t>(gy)] = 0;
	}
	// The stream's pieces are drawn with the walls, after the floor's copy is taken, so their own picture stands in for
	// the bare floor there; and it says where each piece is water.
	int firstRow = moved ? gh : WaterFirstRow;
	int lastRow = moved ? -1 : WaterLastRow;
	if (moved)
		std::memset(WaterBed.data(), 0, count);
	for (const Point &tile : Stream()) {
		const Vec centre = TileCentre(tile);
		if (!moved)
			break;
		if (OutOfView(centre, 40))
			continue;
		const WaterMask &mask = WaterMaskOf(dPiece[tile.x][tile.y]);
		const int left = static_cast<int>(std::lround(centre.x)) - DunFrameWidth - originX;
		// The game draws a piece's floor a pixel lower than its middle says.
		const int top = static_cast<int>(std::lround(centre.y)) - DunFrameHeight / 2 + 1 - originY;
		for (int py = 0; py < DunFrameHeight; py++) {
			const int gy = top + py;
			if (gy < 0 || gy >= gh)
				continue;
			const int from = std::max<int>(left + mask.first[static_cast<size_t>(py)], 0);
			const int to = std::min<int>(left + mask.last[static_cast<size_t>(py)], gw);
			if (to > from)
				std::memcpy(&WaterBed[static_cast<size_t>(gy) * width + static_cast<size_t>(from)], &mask.picture[static_cast<size_t>(py) * 64 + static_cast<size_t>(from - left)], static_cast<size_t>(to - from));
			uint64_t bits = mask.rows[static_cast<size_t>(py)];
			// Only the part of the row in view.
			if (left < 0)
				bits = left > -64 ? bits >> -left << -left : 0;
			if (left + 64 > gw)
				bits = gw - left > 0 ? bits << (left + 64 - gw) >> (left + 64 - gw) : 0;
			if (bits == 0)
				continue;
			const int wetFrom = left + std::countr_zero(bits);
			const int wetTo = left + 64 - std::countl_zero(bits);
			WaterFrom[static_cast<size_t>(gy)] = static_cast<int16_t>(std::min<int>(WaterFrom[static_cast<size_t>(gy)], wetFrom));
			WaterTo[static_cast<size_t>(gy)] = static_cast<int16_t>(std::max<int>(WaterTo[static_cast<size_t>(gy)], wetTo));
			firstRow = std::min(firstRow, gy);
			lastRow = std::max(lastRow, gy);
			uint8_t *row = &WaterWet[static_cast<size_t>(gy) * width];
			while (bits != 0) {
				row[left + std::countr_zero(bits)] = 1;
				bits &= bits - 1;
			}
		}
	}
	WaterFirstRow = firstRow;
	WaterLastRow = lastRow;
	const Surface world = WorldBackBuffer();
	if (lastRow < firstRow || !FloorFresh || FloorSurface == nullptr || world.w() != FloorSurface->w || world.h() != FloorSurface->h || world.w() != worldSize.width || world.h() != worldSize.height)
		return;

	const weather::State &weatherNow = weather::Current();
	// Rain breaks the water up: less shows in it while it falls.
	const float calm = 1 - 0.6F * std::clamp(weatherNow.strength, 0.F, 1.F);
	const float amount = ReflectAmount();
	// How far down the water a figure shows, and how far the bank does, in game pixels.
	const float figureReach = std::clamp(atmosphere::Value("reflect_reach", 110.F), 8.F, 200.F);
	const float reach = std::clamp(atmosphere::Value("reflect_bank_reach", 14.F), 2.F, 60.F);
	const float bank = atmosphere::Value("reflect_bank", 0.15F) * amount;
	const float wobble = atmosphere::Value("reflect_wobble", 1.1F);
	const float skyAmount = atmosphere::Value("reflect_sky", 0.07F) * amount;
	const hd::light::Rgb skyLight = hd::light::Sky();
	const std::array<float, 3> sky { 255 * skyAmount * 0.35F * skyLight.r, 255 * skyAmount * 0.42F * skyLight.g, 255 * skyAmount * 0.62F * skyLight.b };
	// The bank's mirror lies this far up it from the water's edge, in game pixels.
	constexpr int Gap = 4;
	const int depthEnd = static_cast<int>(reach);
	static std::vector<float> fades;
	static std::vector<float> slides;
	static std::vector<float> opens;
	fades.resize(static_cast<size_t>(depthEnd) + 1);
	slides.resize(static_cast<size_t>(depthEnd) + 1);
	opens.resize(21);
	for (int d = 0; d <= depthEnd; d++) {
		const float along = static_cast<float>(d) / reach;
		// The taps below add up to 256 between them.
		fades[static_cast<size_t>(d)] = bank * calm * std::pow(std::max(1 - along, 0.F), 1.2F) / 256;
		slides[static_cast<size_t>(d)] = wobble * (0.35F + along);
	}
	for (int d = 0; d <= 20; d++)
		opens[static_cast<size_t>(d)] = SmoothStep(2.F, 20.F, static_cast<float>(d));
	// The ripples: two slow waves, fixed to the ground so they don't swim when the view moves. One turn in four seconds.
	const float phase = std::fmod(AmbientTime, 4000.F) * (2 * Pi / 4000.F);
	static std::vector<float> columnSin;
	static std::vector<float> columnCos;
	columnSin.resize(width);
	columnCos.resize(width);
	for (int gx = 0; gx < gw; gx++) {
		const float x = 2.F * static_cast<float>(originX + gx);
		columnSin[static_cast<size_t>(gx)] = std::sin(x * 0.031F);
		columnCos[static_cast<size_t>(gx)] = std::cos(x * 0.031F);
	}
	WaterColumns.assign(width, WaterColumn {});

	const auto wetAt = [&](int gx, int gy) { return gy >= 0 && gy < gh && WaterWet[static_cast<size_t>(gy) * width + static_cast<size_t>(gx)] != 0; };
	// One reading of the bank's light serves the columns close beside it.
	int lightX = -100;
	int lightY = -100;
	std::array<float, 3> lightNear {};
	// Row by row, each column remembering where its run of water began.
	for (int gy = firstRow; gy <= lastRow; gy++) {
		const int from = WaterFrom[static_cast<size_t>(gy)];
		const int to = WaterTo[static_cast<size_t>(gy)];
		if (to <= from)
			continue;
		const float y = 2.F * static_cast<float>(originY + gy);
		const float rowWave = std::sin(y * 0.21F + phase);
		const float rowSin = std::sin(y * 0.083F - phase);
		const float rowCos = std::cos(y * 0.083F - phase);
		const float breathe = 0.9F + 0.1F * rowSin;
		const uint8_t *wet = &WaterWet[static_cast<size_t>(gy) * width];
		const uint8_t *bed = &WaterBed[static_cast<size_t>(gy) * width];
		const uint8_t *shown = world.at(0, gy * scale);
		uint32_t *out = &WaterAdd[static_cast<size_t>(gy) * width];
		for (int gx = from; gx < to; gx++) {
			if (wet[gx] == 0)
				continue;
			WaterColumn &column = WaterColumns[static_cast<size_t>(gx)];
			// A few pixels of rock or foam in the stream don't start the water again below them.
			if (column.lastRow < gy - 4) {
				// Water that runs off the top of the view has no bank in sight to mirror.
				column.top = gy > 0 ? gy : -100000;
				column.edge = static_cast<float>(column.top);
				if (gy > 0) {
					// The far bank's own light, for what stands on it.
					if (std::abs(gx - lightX) > 6 || std::abs(gy - lightY) > 6) {
						const hd::light::Rgb light = LightOf(Vec { static_cast<float>(originX + gx), static_cast<float>(originY + gy - Gap) });
						lightNear = { light.r, light.g, light.b };
						lightX = gx;
						lightY = gy;
					}
					column.light = lightNear;
					// The water's edge is ragged from one column to the next: the mirror lies along it evened out over
					// the columns to either side, or the reflection breaks up into upright streaks.
					int sum = gy;
					int found = 1;
					for (int dx = -3; dx <= 3; dx++) {
						const int nx = gx + dx;
						if (dx == 0 || nx < 0 || nx >= gw)
							continue;
						int ny = gy;
						int steps = 0;
						if (wetAt(nx, ny)) {
							while (steps < 8 && wetAt(nx, ny - 1)) {
								ny--;
								steps++;
							}
						} else {
							while (steps < 8 && !wetAt(nx, ny)) {
								ny++;
								steps++;
							}
						}
						if (steps < 8) {
							sum += ny;
							found++;
						}
					}
					column.edge = static_cast<float>(sum) / static_cast<float>(found);
				}
			}
			column.lastRow = gy;
			// Not where something stands in front of the water.
			if (shown[gx * scale] != bed[gx]) {
				out[gx] = nothing;
				continue;
			}
			const int depth = gy - column.top;
			float r = 0;
			float g = 0;
			float b = 0;
			if (depth >= 2) {
				// A touch of the sky in the open water, breathing very slightly.
				const float open = breathe * (depth < 20 ? opens[static_cast<size_t>(depth)] : 1.F);
				r = sky[0] * open;
				g = sky[1] * open;
				b = sky[2] * open;
			}
			if (depth <= depthEnd && bank > 0) {
				const float wave = rowWave + 0.6F * (rowSin * columnCos[static_cast<size_t>(gx)] + rowCos * columnSin[static_cast<size_t>(gx)]);
				// Between two pixels of what is mirrored, so it slides smoothly and not a whole pixel at a time.
				const float fromX = static_cast<float>(gx) + slides[static_cast<size_t>(depth)] * wave;
				// (Rounded down by way of a whole number well above any slide: quicker than asking for the floor.)
				const int sx = static_cast<int>(fromX + 64.F) - 64;
				const int right = static_cast<int>((fromX - static_cast<float>(sx)) * 256);
				const int sy = static_cast<int>(column.edge - Gap - 0.95F * static_cast<float>(depth) + 0.5F);
				if (sx >= 0 && sx + 1 < gw && sy >= 0) {
					// The bank there, over the two pixels: faint, and in its own colours.
					const uint8_t *thereRow = world.at(sx * scale, sy * scale);
					const SDL_Color &first = system_palette[thereRow[0]];
					const SDL_Color &second = system_palette[thereRow[scale]];
					const float k = fades[static_cast<size_t>(depth)];
					r += k * column.light[0] * static_cast<float>((256 - right) * first.r + right * second.r);
					g += k * column.light[1] * static_cast<float>((256 - right) * first.g + right * second.g);
					b += k * column.light[2] * static_cast<float>((256 - right) * first.b + right * second.b);
				}
			}
			const uint8_t bytes[4] = { static_cast<uint8_t>(std::min(r, 255.F)), static_cast<uint8_t>(std::min(g, 255.F)), static_cast<uint8_t>(std::min(b, 255.F)), 255 };
			std::memcpy(&out[gx], bytes, sizeof(bytes));
		}
	}

	// Whoever stands by the water, mirrored about the line they stand on. A figure's feet are this far up from the foot
	// of its picture, and the water lies this far below the ground they stand on.
	constexpr int FeetUp = 15;
	constexpr int WaterLow = 3;
	for (const MirroredFigure &figure : MirroredFigures) {
		const int wide = figure.sprite.width();
		const int tall = figure.sprite.height();
		const int left = figure.x;
		const int mirror = figure.y - FeetUp + WaterLow;
		const int rowsEnd = std::min({ mirror + static_cast<int>(figureReach), mirror + (mirror - (figure.y - tall)), lastRow, gh - 1 });
		const int rowsFrom = std::max(mirror + 1, firstRow);
		if (wide <= 0 || tall <= 0 || wide > 512 || tall > 512 || rowsEnd < rowsFrom || left + wide + 2 <= 0 || left - 2 >= gw)
			continue;
		bool reaches = false;
		for (int gy = rowsFrom; gy <= rowsEnd && !reaches; gy++)
			reaches = WaterTo[static_cast<size_t>(gy)] > left - 2 && WaterFrom[static_cast<size_t>(gy)] < left + wide + 2;
		if (!reaches)
			continue;
		if (FigureSurface == nullptr || FigureSurface->w < wide || FigureSurface->h < tall) {
			if (FigureSurface != nullptr)
				SDL_FreeSurface(FigureSurface);
			FigureSurface = SDL_CreateRGBSurfaceWithFormat(0, std::max(wide, 160), std::max(tall, 160), 8, SDL_PIXELFORMAT_INDEX8);
			if (FigureSurface == nullptr)
				break;
		}
		const SDL_Rect box { 0, 0, wide, tall };
		SDL_FillRect(FigureSurface, &box, 0);
		ClxDraw(Surface(FigureSurface, box), Point { 0, tall - 1 }, figure.sprite);
		const uint8_t *picture = static_cast<const uint8_t *>(FigureSurface->pixels);
		const ptrdiff_t picturePitch = FigureSurface->pitch;
		// They show in the light they stand in, a little cooled by the water.
		const hd::light::Rgb light = LightOf(Vec { static_cast<float>(originX + left + wide / 2), static_cast<float>(originY + figure.y - FeetUp) });
		const std::array<float, 3> tint { 0.85F * std::min(light.r, 1.5F), 0.93F * std::min(light.g, 1.5F), std::min(light.b, 1.5F) };
		for (int gy = rowsFrom; gy <= rowsEnd; gy++) {
			const int from = std::max<int>({ static_cast<int>(WaterFrom[static_cast<size_t>(gy)]), left - 2, 0 });
			const int to = std::min<int>({ static_cast<int>(WaterTo[static_cast<size_t>(gy)]), left + wide + 2, gw });
			const int depth = gy - mirror;
			const int row = mirror - depth - (figure.y - tall + 1);
			if (to <= from || row < 0 || row >= tall)
				continue;
			const float along = static_cast<float>(depth) / figureReach;
			// The taps below add up to 256 between them.
			const float k = strength * calm * std::pow(std::max(1 - along, 0.F), 0.7F) / 256;
			const float y = 2.F * static_cast<float>(originY + gy);
			const float slide = wobble * (0.35F + along) * (std::sin(y * 0.21F + phase) + 0.6F * std::sin(y * 0.083F - phase + 2.F * static_cast<float>(originX + left) * 0.031F));
			const uint8_t *wet = &WaterWet[static_cast<size_t>(gy) * width];
			const uint8_t *bed = &WaterBed[static_cast<size_t>(gy) * width];
			const uint8_t *shown = world.at(0, gy * scale);
			const uint8_t *source = picture + static_cast<ptrdiff_t>(row) * picturePitch;
			uint32_t *out = &WaterAdd[static_cast<size_t>(gy) * width];
			for (int gx = from; gx < to; gx++) {
				if (wet[gx] == 0 || shown[gx * scale] != bed[gx])
					continue;
				const float fromX = static_cast<float>(gx - left) + slide;
				const int sx = static_cast<int>(fromX + 64.F) - 64;
				const int right = static_cast<int>((fromX - static_cast<float>(sx)) * 256);
				const uint8_t first = sx >= 0 && sx < wide ? source[sx] : 0;
				const uint8_t second = sx + 1 >= 0 && sx + 1 < wide ? source[sx + 1] : 0;
				if (first == 0 && second == 0)
					continue;
				// (A pixel of the picture's colour 0 is no part of the figure.)
				int there[3] = { 0, 0, 0 };
				if (first != 0) {
					const SDL_Color &colour = system_palette[first];
					there[0] += (256 - right) * colour.r;
					there[1] += (256 - right) * colour.g;
					there[2] += (256 - right) * colour.b;
				}
				if (second != 0) {
					const SDL_Color &colour = system_palette[second];
					there[0] += right * colour.r;
					there[1] += right * colour.g;
					there[2] += right * colour.b;
				}
				uint8_t bytes[4];
				std::memcpy(bytes, &out[gx], sizeof(bytes));
				for (int c = 0; c < 3; c++)
					bytes[c] = static_cast<uint8_t>(std::min(static_cast<float>(bytes[c]) + k * tint[static_cast<size_t>(c)] * static_cast<float>(there[c]), 255.F));
				std::memcpy(&out[gx], bytes, sizeof(bytes));
			}
		}
	}

	// Softened (each pixel with the four beside it), as water blurs what it shows; then onto the screen in upright
	// strips, each sent a pixel wider all round than what it draws, so the smooth copy meets only this frame's pixels.
	// All the strips are sent before any is drawn: sending to a picture that waits to be drawn makes the renderer
	// stop and draw everything it holds first.
	constexpr int StripWidth = 128;
	constexpr uint32_t Fields = 0x00FF00FF;
	const auto rowFrom = [&](int gy) { return gy >= 0 && gy < gh ? static_cast<int>(WaterFrom[static_cast<size_t>(gy)]) : gw; };
	const auto rowTo = [&](int gy) { return gy >= 0 && gy < gh ? static_cast<int>(WaterTo[static_cast<size_t>(gy)]) : 0; };
	for (int x0 = 0; x0 < gw && WaterSent < WaterSources.size(); x0 += StripWidth) {
		const int x1 = std::min(x0 + StripWidth, gw);
		// The rows of this strip the softened water reaches.
		int top = gh;
		int bottom = -1;
		for (int gy = firstRow; gy <= lastRow; gy++) {
			if (rowTo(gy) + 1 > x0 && rowFrom(gy) - 1 < x1) {
				top = std::min(top, gy);
				bottom = gy;
			}
		}
		if (bottom < top)
			continue;
		SDL_Rect source;
		source.x = x0;
		source.y = std::max(top - 1, 0);
		source.w = x1 - x0;
		source.h = std::min(bottom + 2, gh) - source.y;
		SDL_Rect rect;
		rect.x = std::max(source.x - 1, 0);
		rect.y = std::max(source.y - 1, 0);
		rect.w = std::min(source.x + source.w + 1, gw) - rect.x;
		rect.h = std::min(source.y + source.h + 1, gh) - rect.y;
		for (int gy = rect.y; gy < rect.y + rect.h; gy++) {
			uint32_t *out = &WaterSoft[static_cast<size_t>(gy) * width];
			// Only as far along the row as this row's water, or the rows' above and below, can reach.
			const int end = std::min(rect.x + rect.w, gw - 1);
			const int from = std::clamp(std::min({ rowFrom(gy - 1), rowFrom(gy), rowFrom(gy + 1) }) - 1, std::max(rect.x, 1), end);
			const int to = std::clamp(std::max({ rowTo(gy - 1), rowTo(gy), rowTo(gy + 1) }) + 1, from, end);
			std::fill(out + rect.x, out + from, nothing);
			std::fill(out + to, out + rect.x + rect.w, nothing);
			if (gy == 0 || gy + 1 >= gh) {
				std::fill(out + from, out + to, nothing);
				continue;
			}
			const uint32_t *in = &WaterAdd[static_cast<size_t>(gy) * width];
			const uint32_t *up = in - width;
			const uint32_t *down = in + width;
			for (int gx = from; gx < to; gx++) {
				const uint32_t low = 4 * (in[gx] & Fields) + (in[gx - 1] & Fields) + (in[gx + 1] & Fields) + (up[gx] & Fields) + (down[gx] & Fields);
				const uint32_t high = 4 * ((in[gx] >> 8) & Fields) + ((in[gx - 1] >> 8) & Fields) + ((in[gx + 1] >> 8) & Fields) + ((up[gx] >> 8) & Fields) + ((down[gx] >> 8) & Fields);
				out[gx] = ((low >> 3) & Fields) | (((high >> 3) & Fields) << 8);
			}
		}
		void *pixels;
		int pitch;
		if (SDL_LockTexture(Layer.water, &rect, &pixels, &pitch) != 0)
			continue;
		for (int y = 0; y < rect.h; y++)
			std::memcpy(static_cast<uint8_t *>(pixels) + static_cast<ptrdiff_t>(y) * pitch, &WaterSoft[static_cast<size_t>(rect.y + y) * width + static_cast<size_t>(rect.x)], static_cast<size_t>(rect.w) * 4);
		SDL_UnlockTexture(Layer.water);
		WaterSources[WaterSent++] = source;
	}
	WaterAt = now;
	draw();
}

} // namespace
#endif

void Render(SDL_Renderer *renderer, Size worldSize, Size logicalSize)
{
#if SDL_VERSION_ATLEAST(2, 0, 18)
	FloorFreshDrawn = FloorFresh;
	FrontFreshDrawn = FrontFresh;
	const uint32_t now = SDL_GetTicks();
	const float elapsed = LastTicks == 0 ? 0.F : static_cast<float>(std::min<uint32_t>(now - LastTicks, 50));
	LastTicks = now;
	// The air reads the HD light, worked out just before this when the HD world is drawn.
	const uint32_t lightCount = hd::light::UpdateCount();
	AirLit = lightCount != LastLightCount;
	LastLightCount = lightCount;
	WeatherSize = { static_cast<float>(worldSize.width), static_cast<float>(worldSize.height) };
	WeatherView = { CameraOrigin, CameraOrigin + WeatherSize * (1 / CameraScale) };
	if (PauseMode == 0)
		Advance(SkillLabEffectMs(elapsed));
	if (renderer == nullptr || worldSize.width <= 0 || logicalSize.width <= 0)
		return;
	LastDrawnScan = ScanFrame;
	const weather::State &sky = weather::Current();
	Haze.clear();
	DrawLampGlow();
	StreamSeen = StreamInView();
	if (!StreamSeen && Haze.indices.empty() && Particles.empty() && Debris.empty() && Rings.empty() && Bolts.empty() && Sigils.empty() && Rituals.empty() && IceSpikes.empty() && Miasmas.empty() && Lobs.empty() && ThornBursts.empty() && Cracks.empty() && Sweeps.empty() && FrameGlows.empty() && Halos.empty() && QuestMarks.empty() && Beams.empty() && LootBeams.empty() && Portals.empty() && ClosingPortals.empty() && Drops.empty() && Splashes.empty() && Motes.empty() && Wisps.empty() && Drips.empty() && Swarms.empty() && Marks.empty() && sky.strength <= 0 && sky.flash <= 0 && Wetness() <= 0.01F && Fogs.empty() && Glints.empty() && Sprays.empty() && Leaves.empty()) {
		FrontFresh = false;
		return;
	}

	Glowing.clear();
	Dark.clear();
	Standing.clear();
	Ground.clear();
	GroundDark.clear();
	// The portals' standing shapes go in batches of their own, drawn first, so a hero in front of one can go over it.
	// So do the flames of the torches and braziers a hero or monster stands in front of.
	PortalStanding.clear();
	PortalGlowing.clear();
	DrawPortals();
	for (const Ring &glow : FrameGlows) {
		if (FlameIsBehind(glow.flame))
			SoftDisc(Glowing, glow.pos, glow.r1, glow.colour, glow.alpha, false);
	}
	DrawParticles(true);
	std::swap(Standing, PortalStanding);
	std::swap(Glowing, PortalGlowing);
	DrawHalos();
	DrawCracks();
	DrawSigils();
	DrawMiasmas();
	DrawRituals();
	DrawBeams();
	DrawLootBeams();
	DrawIceSpikes();
	DrawRings();
	DrawComets();
	DrawLobs();
	DrawThorns();
	DrawBolts();
	DrawSweeps();
	DrawQuestMarks();
	DrawParticles();
	DrawDebris();
	DrawWeather();
	DrawMarks();
	DrawCrackShadow();
	DrawAir();

	const float toLogical = static_cast<float>(logicalSize.width) / static_cast<float>(worldSize.width);
	SceneToLogical = toLogical;
	const bool targets = Layer.ensure(renderer, worldSize);
	const std::optional<SDL_Rect> cut = targets ? FillFloorMask(worldSize) : std::nullopt;
	// Idea 66: the stream's reflections go on the water first, under every other effect.
	if (targets)
		DrawReflections(renderer, worldSize, toLogical);
	FloorFresh = false;
	// The red portal's heat shimmer goes first, under every effect, as it redraws the world behind them.
	if (targets)
		DrawHeatShimmer(renderer, worldSize, toLogical);

	// Scorch marks on the floor, cut away where something stands on it, then smoke, dust and debris: all blend
	// straight onto the world.
	if (cut && !GroundDark.indices.empty()) {
		SDL_SetRenderTarget(renderer, Layer.ground);
		SDL_SetRenderDrawColor(renderer, 0, 0, 0, 0);
		SDL_RenderClear(renderer);
		SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
		Submit(renderer, GroundDark, 1);
		SDL_RenderCopy(renderer, Layer.mask, &*cut, &*cut);
		WorldTarget(renderer);
		SDL_RenderCopy(renderer, Layer.ground, nullptr, nullptr);
	} else {
		SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
		Submit(renderer, GroundDark, toLogical);
	}
	SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
	Submit(renderer, Dark, toLogical);

	if (!targets) {
		// No render targets: the glow goes straight on, without bloom.
		SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_ADD);
		Submit(renderer, Ground, toLogical);
		SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
		Submit(renderer, PortalStanding, toLogical);
		SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_ADD);
		Submit(renderer, PortalGlowing, toLogical);
		SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
		Submit(renderer, Standing, toLogical);
		SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_ADD);
		Submit(renderer, Glowing, toLogical);
		Submit(renderer, Haze, toLogical);
		SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_NONE);
		FrontFresh = false;
		return;
	}
	// The glowing layer adds up on black (opaque, so copying it with additive blending adds its colours). The glow on
	// the floor goes on by itself first, cut away where something stands on it, and without bloom: a lava lake's bloom
	// spread over the skills and monsters on it and hid them (Curtis 2026-10-19).
	if (!Ground.indices.empty()) {
		// Only the part of the view the floor glow lies in is cleared, cut and copied: a wet street's shine under one
		// lamp shouldn't cost three passes over the whole view. The cleared part is two pixels wider than the copied
		// one, so the smooth copy never reaches what the layer held before.
		const SDL_Rect whole { 0, 0, worldSize.width, worldSize.height };
		const SDL_Rect cleared = BoundsOf(Ground, whole, 4);
		const SDL_Rect shown = BoundsOf(Ground, whole, 2);
		SDL_SetRenderTarget(renderer, Layer.full);
		SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
		SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_NONE);
		SDL_RenderFillRect(renderer, &cleared);
		SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_ADD);
		Submit(renderer, Ground, 1);
		SDL_Rect part;
		if (cut && SDL_IntersectRect(&*cut, &cleared, &part))
			SDL_RenderCopy(renderer, Layer.mask, &part, &part);
		WorldTarget(renderer);
		SDL_SetTextureBlendMode(Layer.full, SDL_BLENDMODE_ADD);
		const SDL_FRect dest { static_cast<float>(shown.x) * toLogical, static_cast<float>(shown.y) * toLogical, static_cast<float>(shown.w) * toLogical, static_cast<float>(shown.h) * toLogical };
		SDL_RenderCopyF(renderer, Layer.full, &shown, &dest);
	}
	// The portals, and over them the heroes standing in front of them.
	if (!PortalStanding.indices.empty() || !PortalGlowing.indices.empty()) {
		SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
		Submit(renderer, PortalStanding, toLogical);
		if (!PortalGlowing.indices.empty())
			SubmitGlow(renderer, PortalGlowing);
		DrawFront(renderer, worldSize, toLogical);
	}
	FrontFresh = false;
	// What stands on the floor and hides it: blended straight on, over the floor glow and under the glowing layer.
	SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
	Submit(renderer, Standing, toLogical);
	// The glow and its bloom are seven passes over the whole view: not worth making when nothing glows (Tristram with
	// only its mist and rain in the air: Curtis 2026-11-14, ten frames a second lost to the rain).
	if (!Glowing.indices.empty())
		SubmitGlow(renderer, Glowing);
	// Idea 66: the glow in the air is soft as it is drawn, so it goes straight on.
	if (!Haze.indices.empty()) {
		SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_ADD);
		Submit(renderer, Haze, toLogical);
	}
	SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_NONE);
#else
	(void)renderer;
	(void)worldSize;
	(void)logicalSize;
#endif
}

#if SDL_VERSION_ATLEAST(2, 0, 18)
namespace {

uint8_t LensByte(float value)
{
	return static_cast<uint8_t>(std::clamp(value, 0.F, 1.F) * 255.F + 0.5F);
}

/**
 * @brief The water on the screen is drawn as one sheet. Every piece of water (LensWater) adds a smooth round hump to a
 * sum worked out on a grid of small squares over the screen. Where the sum is over LensEdge there is water, so pieces
 * that touch run together into one outline with no seam, and the sum is also how the water's surface lies: it stands
 * highest over the middles of its pieces and falls to the glass at its edge, the same for a pool of many pieces as for
 * one drop. The game's picture is seen through it shifted by that slope, as water on glass bends what is behind it.
 * Only the squares with water in them are drawn.
 *
 * A hump reaches further than the piece's own radius (this many radii), falling away smoothly to nothing; for a piece
 * by itself the sum is LensEdge at its radius. Two pieces close together push the sum up between them, so their
 * outlines reach for each other and join before the pieces themselves meet.
 */
constexpr float LensShapeReach = 1.5F;
constexpr float LensEdge = 0.17147F;
/**
 * @brief How soon the water's surface levels off inside its edge: the higher, the narrower the band along its outline
 * where it slopes (and so bends the view and takes the light), and the flatter and clearer its middle.
 */
constexpr float LensDome = 2.5F;
/**
 * @brief How far off the water looks for the light it gathers where it is steepest, in screen heights; and how much of
 * that it already looks off where it lies all but flat.
 */
constexpr float LensFarReach = 1.2F;
constexpr float LensFarNear = 0.5F;

/**
 * @brief The grid is kept in tiles of this many squares a side. A tile whose water hasn't changed since it was last
 * drawn keeps its mesh, so a screen of still drops costs next to nothing to draw again; only where water moves, lands or
 * dries is anything worked out.
 */
constexpr int LensTileCells = 8;
constexpr int LensTilePoints = LensTileCells + 1;
/** @brief (The sums are needed a point further out all round, for their slopes.) */
constexpr int LensTileSpan = LensTileCells + 3;

/** @brief One piece of water as the sheet sees it this frame. */
struct LensSeen {
	float x;
	float y;
	/** @brief How far its hump reaches. */
	float reach;
	float reachInverse;
	/** @brief How much it adds to the sum at its middle, and the same times its radius (which says how big the water is there). */
	float shape;
	float size;
	/** @brief The same again if it is the thin film of a run's track, which takes the light differently (else 0). */
	float film;
	/** @brief The tiles it reaches. */
	int16_t left;
	int16_t right;
	int16_t top;
	int16_t bottom;
	/** @brief A number that changes whenever it does (LensTile::made). */
	uint64_t mark;
};

struct LensTile {
	/** @brief The frame it last had water in. */
	uint32_t frame = 0;
	/** @brief How many pieces of water reach it this frame, and where they are in LensSheet::pieces. */
	uint32_t count = 0;
	uint32_t first = 0;
	uint32_t filled = 0;
	/** @brief The marks of the water reaching it this frame, added up; and of the water its mesh was made from. */
	uint64_t mark = 0;
	uint64_t made = 0;
	int mesh = -1;
};

/**
 * @brief The squares of one tile that have water in them, as two views of the game's picture at the same points: what
 * lies behind the water, shifted a little (glass), and what lies far round it (light, added on top).
 */
struct LensTileMesh {
	std::vector<SDL_Vertex> glass;
	std::vector<SDL_Vertex> light;
	std::vector<int> indices;
};

/** @brief How the water looks this frame. */
struct LensLook {
	/** @brief The side of a square of the grid, in the UI's pixels. */
	float cell = 1;
	float width = 1;
	float height = 1;
	/** @brief How far the view is shifted where the water's surface slopes one in one, in the UI's pixels. */
	float bend = 0;
	/** @brief How dark the fine outline of the water is, 0 to 1. */
	float rim = 0;
	/** @brief How far off the edge of water looks for its light, in the UI's pixels, and how bright that light is (1 as it is). */
	float far = 0;
	float gain = 0;
	/** @brief How much the thin film of a run's track shines, 0 to 1. */
	float film = 0;
	/** @brief The radius from which water gathers its full light, in the UI's pixels. */
	float full = 1;
	/** @brief How solid the water is, 0 to 1. */
	float seen = 1;
	/** @brief How wide the soft edge of the water is, in the UI's pixels: of the sheet, and of a droplet by itself. */
	float soft = 1;
	float speckSoft = 1;
};

struct LensSheet {
	float cell = 0;
	int columns = 0;
	int rows = 0;
	uint32_t frame = 0;
	std::vector<LensTile> tiles;
	/** @brief The tiles with water in them this frame and the frame before. */
	std::vector<int> touched;
	std::vector<int> touchedBefore;
	/** @brief Which pieces of water reach each tile, tile after tile. */
	std::vector<uint16_t> pieces;
	std::vector<LensTileMesh> meshes;
	std::vector<int> spare;
	std::vector<LensSeen> seen;
	/**
	 * @brief The whole sheet this frame, put together from its tiles, and after them the droplets (LensDrawSpeck). (The
	 * tiles' points are copied here every frame, changed or not: kept in place they would lie scattered through a far
	 * bigger list, and SDL looks every point of the list over each time it is drawn, used or not, which costs more than
	 * the copying.)
	 */
	std::vector<SDL_Vertex> glass;
	std::vector<SDL_Vertex> light;
	std::vector<int> indices;
};

LensSheet Sheet;

uint64_t LensMix(uint64_t h)
{
	h ^= h >> 30;
	h *= 0xBF58476D1CE4E5B9ULL;
	h ^= h >> 27;
	h *= 0x94D049BB133111EBULL;
	h ^= h >> 31;
	return h;
}

uint32_t LensBits(float value)
{
	uint32_t bits;
	std::memcpy(&bits, &value, sizeof(bits));
	return bits;
}

/**
 * @brief Shows the sheet a piece of water. One lying still has its radius and its place rounded to a quarter of a
 * square (less than a pixel), so that while it dries or creeps slowly the tiles it lies in are only worked out again
 * now and then.
 */
void LensSee(LensSheet &sheet, float x, float y, float r, bool still, bool film = false)
{
	const float cell = sheet.cell;
	if (still) {
		r = std::round(r * 4 / cell) * cell / 4;
		x = std::round(x * 4 / cell) * cell / 4;
		y = std::round(y * 4 / cell) * cell / 4;
	}
	if (r <= 0.01F)
		return;
	// The grid can't show a hump narrower than its squares: a piece smaller than one is drawn a square wide and
	// fainter, down to nothing, so the last of a drying drop fades instead of flickering.
	const float wide = std::max(r, cell);
	float weight = 1;
	if (r < cell)
		weight = LensEdge + (1 - LensEdge) * (r / cell) * (r / cell);
	LensSeen lobe;
	lobe.x = x;
	lobe.y = y;
	lobe.reach = wide * LensShapeReach;
	lobe.reachInverse = 1 / (lobe.reach * lobe.reach);
	lobe.shape = weight;
	lobe.size = weight * r;
	lobe.film = film ? weight : 0;
	const float tile = cell * LensTileCells;
	lobe.left = static_cast<int16_t>(std::clamp(static_cast<int>(std::ceil((x - lobe.reach - cell) / tile)) - 1, 0, sheet.columns - 1));
	lobe.right = static_cast<int16_t>(std::clamp(static_cast<int>(std::floor((x + lobe.reach + cell) / tile)), 0, sheet.columns - 1));
	lobe.top = static_cast<int16_t>(std::clamp(static_cast<int>(std::ceil((y - lobe.reach - cell) / tile)) - 1, 0, sheet.rows - 1));
	lobe.bottom = static_cast<int16_t>(std::clamp(static_cast<int>(std::floor((y + lobe.reach + cell) / tile)), 0, sheet.rows - 1));
	if (x + lobe.reach < -cell || y + lobe.reach < -cell || x - lobe.reach > cell * static_cast<float>(sheet.columns * LensTileCells + 1) || y - lobe.reach > cell * static_cast<float>(sheet.rows * LensTileCells + 1))
		return;
	lobe.mark = LensMix((static_cast<uint64_t>(LensBits(x)) << 32 | LensBits(y)) + LensMix(LensBits(r)));
	sheet.seen.push_back(lobe);
}

/**
 * @brief One point of the water as the two views of the game's picture there (LensTileMesh), from how its surface slopes
 * (hx, hy: one in one at the edge of a drop, flat in its middle), how solid it is, how small (thin: 1 a full drop) and
 * how much of it is the film of a run's track.
 */
void LensPoint(std::vector<SDL_Vertex> &glass, std::vector<SDL_Vertex> &light, const LensLook &look, float x, float y, float hx, float hy, float solid, float thin, float filmy)
{
	// What shows through the water is the game's picture behind it, shifted up its slope: not at all in its middle,
	// where it lies flat, and well to the other side at its edge, as through a lens.
	const float u = std::clamp((x + look.bend * hx) / look.width, 0.002F, 0.998F);
	const float v = std::clamp((y + look.bend * hy) / look.height, 0.002F, 0.998F);
	const float tilt = std::sqrt(hx * hx + hy * hy);
	const float rise = std::min(tilt * tilt, 1.F);
	// On top of that it gathers light from all round, as every drop on a window holds the whole view small and upside
	// down: the same view in each, looked at further off the steeper the water. So the sky lies in the lower part of
	// every drop and a lamp glints at the same spot in each. Its upper edge, which looks down at the dark ground, is a
	// shade darker than what is behind it. Thin water (a droplet, the track of a run) gathers less than a full drop.
	// (The film a run leaves is too thin and flat for any of that: it only shines a little all over, with the sky's
	// light.)
	const float away = std::max(rise * thin, look.film * filmy) * look.gain;
	const float off = look.far * (LensFarNear + (1 - LensFarNear) * rise);
	float farU = std::clamp((look.width * 0.5F + off * hx) / look.width, 0.01F, 0.99F);
	float farV = std::clamp(((LensSkyBand + 0.5F) * look.height + off * hy) / ((1 + LensSkyBand) * look.height), 0.01F, 0.99F);
	farU += (0.5F - farU) * filmy;
	farV += ((LensSkyBand - 0.06F) / (1 + LensSkyBand) - farV) * filmy;
	const float down = 0.5F + 0.5F * hy / std::max(tilt, 0.001F);
	const uint8_t shade = LensByte(1 - look.rim * rise * rise * down * thin);
	const uint8_t lit = LensByte(away);
	glass.push_back({ { x, y }, { shade, shade, shade, LensByte(solid) }, { u, v } });
	// (The light stops a little short of the water's soft outer fringe.)
	light.push_back({ { x, y }, { lit, lit, lit, LensByte(solid * (0.3F + 0.7F * solid)) }, { farU, farV } });
}

/** @brief How steep a drop by itself is, `at` of the way from its middle to its edge (LensMakeTile works out the same from the sums). */
float LensDomeSlope(float at)
{
	const float in = 1 - at * at / (LensShapeReach * LensShapeReach);
	const float deep = LensDome * std::max(in * in * in - LensEdge, 0.F);
	return 1.215F * 6 * in * in * at / (LensShapeReach * LensShapeReach) / (1 + deep * (1 + deep * (0.5F + deep * (1.F / 6))));
}

/** @brief A droplet with a radius under this many units is too small to bend the view to any effect: only its light is drawn. */
constexpr float LensSpeckBends = 1.9F;

/**
 * @brief A droplet by itself, drawn as a small disc of its own, a little out of round. Droplets are most of the water on
 * the screen and the smallest, a few squares of the grid across: there, each would cost as much to draw as a drop many
 * times its size. (One that water lands on or beside is a drop from then on and joins the sheet.)
 */
void LensDrawSpeck(LensSheet &sheet, const LensLook &look, const LensWater &piece, int sides)
{
	// (Six corners for the smallest, eight for the rest.)
	static const std::array<std::array<float, 16>, 2> AllCorners = [] {
		std::array<std::array<float, 16>, 2> corners {};
		for (int which = 0; which < 2; which++) {
			const int count = which == 0 ? 6 : 8;
			for (int n = 0; n < count; n++) {
				const float angle = 2 * Pi * static_cast<float>(n) / static_cast<float>(count);
				corners[which][2 * n] = std::cos(angle);
				corners[which][2 * n + 1] = std::sin(angle);
			}
		}
		return corners;
	}();
	const int Sides = sides;
	const std::array<float, 16> &Corners = AllCorners[sides == 6 ? 0 : 1];
	if (piece.r <= 0.01F)
		return;
	// Smaller than its own soft edge it is drawn that wide and fainter, down to nothing: the last of a drying droplet
	// fades instead of flickering.
	const float least = look.speckSoft * 0.85F;
	const float r = std::max(piece.r, least);
	const float solid = look.seen * (piece.r < least ? (piece.r / least) * (piece.r / least) : 1.F);
	const float inner = std::max(r - 0.5F * look.speckSoft, r * 0.45F);
	const float outer = r + 0.5F * look.speckSoft;
	// Its surface at the inner ring of corners and at the outer one, which is the same all the way round (LensPoint
	// has it point by point).
	const float thin = std::clamp(piece.r / look.full, 0.25F, 1.F);
	const float steep = std::min(LensDomeSlope(inner / r), 1.F);
	const float rise = steep * steep;
	const float bendIn = look.bend * steep / look.width;
	const float bendOut = look.bend * 1.15F / look.width;
	const float tall = look.width / look.height;
	const float offIn = look.far * (LensFarNear + (1 - LensFarNear) * rise) * steep / look.width;
	const float offOut = look.far * 1.15F / look.width;
	const float skyV = (LensSkyBand + 0.5F) / (1 + LensSkyBand);
	const float skyTall = look.width / ((1 + LensSkyBand) * look.height);
	const uint8_t litIn = LensByte(rise * thin * look.gain);
	const uint8_t litOut = LensByte(thin * look.gain);
	const uint8_t alpha = LensByte(solid);
	// (Each corner a little nearer or further than the last: no two droplets the same shape.)
	uint32_t shape = (LensBits(piece.toX) ^ LensBits(piece.toY) * 0x9E3779B1U) * 0x85EBCA77U;
	const int base = static_cast<int>(sheet.glass.size());
	const float u = piece.x / look.width;
	const float v = piece.y / look.height;
	sheet.glass.push_back({ { piece.x, piece.y }, { 255, 255, 255, alpha }, { std::clamp(u, 0.002F, 0.998F), std::clamp(v, 0.002F, 0.998F) } });
	sheet.light.push_back({ { piece.x, piece.y }, { 0, 0, 0, alpha }, { 0.5F, skyV } });
	for (int n = 0; n < Sides; n++) {
		const float reach = 0.86F + 0.28F * static_cast<float>(shape >> 28) / 15.F;
		shape = shape << 4 | shape >> 28;
		const float cx = Corners[2 * n];
		const float cy = Corners[2 * n + 1];
		const float xIn = piece.x + cx * inner * reach;
		const float yIn = piece.y + cy * inner * reach;
		const float xOut = piece.x + cx * outer * reach;
		const float yOut = piece.y + cy * outer * reach;
		// (The surface slopes up towards the middle, so the views are shifted that way: inwards.)
		sheet.glass.push_back({ { xIn, yIn }, { 255, 255, 255, alpha }, { std::clamp(xIn / look.width - cx * bendIn, 0.002F, 0.998F), std::clamp(yIn / look.height - cy * bendIn * tall, 0.002F, 0.998F) } });
		sheet.light.push_back({ { xIn, yIn }, { litIn, litIn, litIn, alpha }, { std::clamp(0.5F - cx * offIn, 0.01F, 0.99F), std::clamp(skyV - cy * offIn * skyTall, 0.01F, 0.99F) } });
		sheet.glass.push_back({ { xOut, yOut }, { 255, 255, 255, 0 }, { std::clamp(xOut / look.width - cx * bendOut, 0.002F, 0.998F), std::clamp(yOut / look.height - cy * bendOut * tall, 0.002F, 0.998F) } });
		sheet.light.push_back({ { xOut, yOut }, { litOut, litOut, litOut, 0 }, { std::clamp(0.5F - cx * offOut, 0.01F, 0.99F), std::clamp(skyV - cy * offOut * skyTall, 0.01F, 0.99F) } });
	}
	const size_t before = sheet.indices.size();
	sheet.indices.resize(before + static_cast<size_t>(Sides) * 9);
	int *to = sheet.indices.data() + before;
	for (int n = 0; n < Sides; n++) {
		const int a = base + 1 + 2 * n;
		const int b = base + 1 + 2 * ((n + 1) % Sides);
		for (const int corner : { base, a, b, a, a + 1, b + 1, a, b + 1, b })
			*to++ = corner;
	}
}

/** @brief Works out one tile: the two sums at its grid points from the water reaching it, then the squares that are wet. */
void LensMakeTile(LensTileMesh &mesh, const LensSheet &sheet, const LensLook &look, int tileX, int tileY, const uint16_t *pieces, uint32_t count)
{
	static std::array<float, LensTileSpan * LensTileSpan> shape;
	static std::array<float, LensTileSpan * LensTileSpan> size;
	static std::array<float, LensTileSpan * LensTileSpan> film;
	static std::array<float, LensTilePoints * LensTilePoints> alpha;
	static std::array<int16_t, LensTilePoints * LensTilePoints> slot;
	mesh.glass.clear();
	mesh.light.clear();
	mesh.indices.clear();
	shape.fill(0);
	size.fill(0);
	film.fill(0);
	const float cell = look.cell;
	// (The sums' first point is one out from the tile's own first.)
	const int firstX = tileX * LensTileCells - 1;
	const int firstY = tileY * LensTileCells - 1;
	for (uint32_t n = 0; n < count; n++) {
		const LensSeen &lobe = sheet.seen[pieces[n]];
		const int i0 = std::max(static_cast<int>(std::ceil((lobe.x - lobe.reach) / cell)) - firstX, 0);
		const int i1 = std::min(static_cast<int>(std::floor((lobe.x + lobe.reach) / cell)) - firstX, LensTileSpan - 1);
		const int j0 = std::max(static_cast<int>(std::ceil((lobe.y - lobe.reach) / cell)) - firstY, 0);
		const int j1 = std::min(static_cast<int>(std::floor((lobe.y + lobe.reach) / cell)) - firstY, LensTileSpan - 1);
		for (int j = j0; j <= j1; j++) {
			const float dy = static_cast<float>(firstY + j) * cell - lobe.y;
			float *shapeRow = shape.data() + j * LensTileSpan;
			float *sizeRow = size.data() + j * LensTileSpan;
			float *filmRow = film.data() + j * LensTileSpan;
			for (int i = i0; i <= i1; i++) {
				const float dx = static_cast<float>(firstX + i) * cell - lobe.x;
				const float in = 1 - (dx * dx + dy * dy) * lobe.reachInverse;
				if (in <= 0)
					continue;
				const float hump = in * in * in;
				shapeRow[i] += lobe.shape * hump;
				sizeRow[i] += lobe.size * hump;
				filmRow[i] += lobe.film * hump;
			}
		}
	}

	// How solid the sheet is at each point: from none to all across its soft edge, which lies where the first sum is
	// LensEdge (how far off that is, is the sum's distance from it over its slope).
	const float half = 0.5F / cell;
	const float least = LensEdge / (3 * look.soft);
	bool wet = false;
	for (int j = 0; j < LensTilePoints; j++) {
		for (int i = 0; i < LensTilePoints; i++) {
			const float *at = shape.data() + (j + 1) * LensTileSpan + i + 1;
			float solid = 0;
			if (at[0] > 0 || at[-1] > 0 || at[1] > 0 || at[-LensTileSpan] > 0 || at[LensTileSpan] > 0) {
				const float gx = (at[1] - at[-1]) * half;
				const float gy = (at[LensTileSpan] - at[-LensTileSpan]) * half;
				const float slope = std::max(std::sqrt(gx * gx + gy * gy), least);
				solid = std::clamp(0.5F + (at[0] - LensEdge) / (slope * look.soft), 0.F, 1.F) * look.seen;
			}
			alpha[j * LensTilePoints + i] = solid;
			wet = wet || solid > 0;
		}
	}
	if (!wet)
		return;
	slot.fill(-1);
	const auto point = [&](int i, int j) {
		int16_t &made = slot[j * LensTilePoints + i];
		if (made >= 0)
			return static_cast<int>(made);
		const float *at = shape.data() + (j + 1) * LensTileSpan + i + 1;
		const float x = static_cast<float>(tileX * LensTileCells + i) * cell;
		const float y = static_cast<float>(tileY * LensTileCells + j) * cell;
		const float solid = alpha[j * LensTilePoints + i];
		const float gx = (at[1] - at[-1]) * half;
		const float gy = (at[LensTileSpan] - at[-LensTileSpan]) * half;
		// How the water's surface slopes here. It rises from the glass at the water's edge and flattens further in, the
		// more the higher the sum: so it is a dome over a drop by itself and one smooth surface over a pool, however
		// many pieces lie under it. Times how big the water is here (a radius), it slopes one in one at the edge of a
		// drop of any size.
		const float sum = std::max(at[0], 0.02F);
		const float deep = LensDome * std::max(sum - LensEdge, 0.F);
		const float steepness = 1.215F * size[(j + 1) * LensTileSpan + i + 1] / (sum * (1 + deep * (1 + deep * (0.5F + deep * (1.F / 6)))));
		float hx = steepness * gx;
		float hy = steepness * gy;
		const float most = hx * hx + hy * hy;
		if (most > 1.69F) {
			hx *= 1.3F / std::sqrt(most);
			hy *= 1.3F / std::sqrt(most);
		}
		const float thin = std::clamp(size[(j + 1) * LensTileSpan + i + 1] / (sum * look.full), 0.25F, 1.F);
		const float filmy = std::clamp(film[(j + 1) * LensTileSpan + i + 1] / sum, 0.F, 1.F);
		made = static_cast<int16_t>(mesh.glass.size());
		LensPoint(mesh.glass, mesh.light, look, x, y, hx, hy, solid, thin, filmy);
		return static_cast<int>(made);
	};
	for (int j = 0; j < LensTileCells; j++) {
		for (int i = 0; i < LensTileCells; i++) {
			const float a = alpha[j * LensTilePoints + i];
			const float b = alpha[j * LensTilePoints + i + 1];
			const float c = alpha[(j + 1) * LensTilePoints + i + 1];
			const float d = alpha[(j + 1) * LensTilePoints + i];
			if (a <= 0 && b <= 0 && c <= 0 && d <= 0)
				continue;
			const int pa = point(i, j);
			const int pb = point(i + 1, j);
			const int pc = point(i + 1, j + 1);
			const int pd = point(i, j + 1);
			// Each square is two triangles: cut along the diagonal whose ends are more alike, which follows the edge.
			const bool along = std::abs(a - c) <= std::abs(b - d);
			const std::array<int, 6> corners = along ? std::array<int, 6> { pa, pb, pc, pa, pc, pd } : std::array<int, 6> { pa, pb, pd, pb, pc, pd };
			mesh.indices.insert(mesh.indices.end(), corners.begin(), corners.end());
		}
	}
}

/** @brief Puts the sheet together for this frame from the water shown to it (LensSee): which tiles changed are made again. */
int LensBuild(LensSheet &sheet, const LensLook &look, uint64_t lookMark)
{
	sheet.frame++;
	std::swap(sheet.touched, sheet.touchedBefore);
	sheet.touched.clear();
	for (const LensSeen &lobe : sheet.seen) {
		for (int ty = lobe.top; ty <= lobe.bottom; ty++) {
			for (int tx = lobe.left; tx <= lobe.right; tx++) {
				LensTile &tile = sheet.tiles[ty * sheet.columns + tx];
				if (tile.frame != sheet.frame) {
					tile.frame = sheet.frame;
					tile.count = 0;
					tile.mark = lookMark;
					sheet.touched.push_back(ty * sheet.columns + tx);
				}
				tile.count++;
				tile.mark += lobe.mark;
			}
		}
	}
	uint32_t total = 0;
	for (const int index : sheet.touched) {
		LensTile &tile = sheet.tiles[index];
		tile.first = total;
		tile.filled = 0;
		total += tile.count;
	}
	sheet.pieces.resize(total);
	for (size_t n = 0; n < sheet.seen.size(); n++) {
		const LensSeen &lobe = sheet.seen[n];
		for (int ty = lobe.top; ty <= lobe.bottom; ty++) {
			for (int tx = lobe.left; tx <= lobe.right; tx++) {
				LensTile &tile = sheet.tiles[ty * sheet.columns + tx];
				sheet.pieces[tile.first + tile.filled++] = static_cast<uint16_t>(n);
			}
		}
	}
	// A tile the water has left gives its mesh back.
	for (const int index : sheet.touchedBefore) {
		LensTile &tile = sheet.tiles[index];
		if (tile.frame != sheet.frame && tile.mesh >= 0) {
			sheet.spare.push_back(tile.mesh);
			tile.mesh = -1;
		}
	}
	int made = 0;
	sheet.glass.clear();
	sheet.light.clear();
	sheet.indices.clear();
	for (const int index : sheet.touched) {
		LensTile &tile = sheet.tiles[index];
		if (tile.mesh < 0 || tile.made != tile.mark) {
			if (tile.mesh < 0) {
				if (sheet.spare.empty()) {
					tile.mesh = static_cast<int>(sheet.meshes.size());
					sheet.meshes.emplace_back();
				} else {
					tile.mesh = sheet.spare.back();
					sheet.spare.pop_back();
				}
			}
			tile.made = tile.mark;
			LensMakeTile(sheet.meshes[tile.mesh], sheet, look, index % sheet.columns, index / sheet.columns, sheet.pieces.data() + tile.first, tile.count);
			made++;
		}
		const LensTileMesh &mesh = sheet.meshes[tile.mesh];
		if (mesh.indices.empty())
			continue;
		const int base = static_cast<int>(sheet.glass.size());
		sheet.glass.insert(sheet.glass.end(), mesh.glass.begin(), mesh.glass.end());
		sheet.light.insert(sheet.light.end(), mesh.light.begin(), mesh.light.end());
		const size_t before = sheet.indices.size();
		sheet.indices.resize(before + mesh.indices.size());
		int *to = sheet.indices.data() + before;
		const int *from = mesh.indices.data();
		for (size_t n = mesh.indices.size(); n > 0; n--)
			*to++ = base + *from++;
	}
	return made;
}

/** @brief The air over the Hell crack, from just above the floor up to the height the heat wavers to, in world pixels. */
constexpr float CrackHazeHigh = 120;

/** @brief Whether the air over the Hell crack wavers in view (feel "hellcrack", crack_haze), so the world goes to its picture. */
bool CrackHazeWanted()
{
	if (leveltype != DTYPE_TOWN || !HellCrack.found || atmosphere::Strength(atmosphere::Knob::HellCrack) <= 0 || atmosphere::Value("crack_haze", 1) <= 0)
		return false;
	return !OutOfView(HellCrack.middle - Vec { 0, CrackHazeHigh / 2 }, HellCrack.half + CrackHazeHigh);
}

/**
 * @brief The air over the Hell crack wavers in its heat: the world's picture (Scene) laid back over itself through a
 * fine mesh whose corners are pushed a little this way and that, in waves that run up through the air, strongest just
 * over the crack and fading out to every edge, so it never shows where it stops. Drawn as the picture goes to the window.
 */
void DrawCrackHaze(SDL_Renderer *renderer)
{
	const HellCrackState &crack = HellCrack;
	const float strength = std::min(atmosphere::Strength(atmosphere::Knob::HellCrack), 2.F) * atmosphere::Value("crack_haze", 1);
	if (strength <= 0 || Scene.width <= 0 || Scene.height <= 0)
		return;
	// The air over the crack, in world pixels: along it and a little past its ends, from a little below it up.
	const Vec e0 = crack.middle - crack.way * crack.half;
	const Vec e1 = crack.middle + crack.way * crack.half;
	const float left = std::min(e0.x, e1.x) - 34;
	const float right = std::max(e0.x, e1.x) + 34;
	const float top = std::min(e0.y, e1.y) - CrackHazeHigh;
	const float bottom = std::max(e0.y, e1.y) + 14;
	constexpr int Across = 28;
	constexpr int Down = 22;
	static std::vector<SDL_Vertex> vertices;
	static std::vector<int> indices;
	vertices.clear();
	indices.clear();
	const float amplitude = 1.1F * strength;
	for (int j = 0; j <= Down; j++) {
		const float v = static_cast<float>(j) / Down;
		const float wy = top + (bottom - top) * v;
		// Strongest a little over the crack, dying out up into the air and at its foot.
		const float rows = std::clamp(v * 1.4F, 0.F, 1.F) * std::clamp((1 - v) * 5, 0.F, 1.F);
		for (int i = 0; i <= Across; i++) {
			const float u = static_cast<float>(i) / Across;
			const float wx = left + (right - left) * u;
			const float columns = std::sin(Pi * u);
			const float weight = rows * columns;
			// The waves run up through the air, fixed to the world so they don't swim when the view moves.
			const float wave = 0.75F * std::sin(wy * 0.12F + AmbientTime * 0.0062F + wx * 0.02F) + 0.25F * std::sin(wy * 0.27F + AmbientTime * 0.0105F - wx * 0.05F);
			const float lift = std::sin(wx * 0.09F + AmbientTime * 0.0051F + wy * 0.05F);
			const Vec shown = ToScreen({ wx, wy }) * SceneToLogical;
			const Vec seen = ToScreen({ wx + wave * amplitude * weight, wy + lift * amplitude * 0.45F * weight }) * SceneToLogical;
			SDL_Vertex vertex;
			vertex.position = { shown.x, shown.y };
			vertex.color = { 255, 255, 255, static_cast<uint8_t>(std::clamp(weight * 1.6F, 0.F, 1.F) * 255) };
			vertex.tex_coord = { seen.x * Scene.scaleX / static_cast<float>(Scene.width), seen.y * Scene.scaleY / static_cast<float>(Scene.height) };
			vertices.push_back(vertex);
		}
	}
	for (int j = 0; j < Down; j++) {
		for (int i = 0; i < Across; i++) {
			const int a = j * (Across + 1) + i;
			const int b = a + 1;
			const int c = a + Across + 1;
			const int d = c + 1;
			indices.insert(indices.end(), { a, b, d, a, d, c });
		}
	}
	SDL_SetTextureBlendMode(Scene.full, SDL_BLENDMODE_BLEND);
	SDL_RenderGeometry(renderer, Scene.full, vertices.data(), static_cast<int>(vertices.size()), indices.data(), static_cast<int>(indices.size()));
	SDL_SetTextureBlendMode(Scene.full, SDL_BLENDMODE_NONE);
}

} // namespace

bool BeginScene(SDL_Renderer *renderer, Size logicalSize)
{
	Scene.open = false;
	Scene.fresh = false;
	// (The world goes to its picture for the water on the screen, or for the air wavering over the Hell crack.)
	if (renderer == nullptr || !(LensWet() || CrackHazeWanted()) || logicalSize.width <= 0 || logicalSize.height <= 0)
		return false;
	if (SDL_GetRenderTarget(renderer) != nullptr)
		return false;
	float scaleX = 1;
	float scaleY = 1;
	SDL_RenderGetScale(renderer, &scaleX, &scaleY);
	// The picture has to be exactly as big as the part of the window the game is drawn to: a pixel short, and a dark line
	// shows along an edge of the screen while it rains. That size is SDL's to say, and can't be had from the UI's size and
	// the scale: SDL fits the UI into the window by one of its sides, and that side's length times the scale can come out a
	// hair under the window's, which rounded down is a pixel short. (SDL gives the size in the UI's pixels: asked with the
	// scale at 1, in the window's own.)
	SDL_Rect view { 0, 0, 0, 0 };
	SDL_RenderSetScale(renderer, 1, 1);
	SDL_RenderGetViewport(renderer, &view);
	SDL_RenderSetScale(renderer, scaleX, scaleY);
	if (!Scene.ensure(renderer, view.w, view.h) || SDL_SetRenderTarget(renderer, Scene.full) != 0)
		return false;
	// The picture is drawn at the window's own scale, so it is the window's pixels one for one.
	SDL_RenderSetScale(renderer, scaleX, scaleY);
	Scene.scaleX = scaleX;
	Scene.scaleY = scaleY;
	Scene.open = true;
	return true;
}

void ResumeScene(SDL_Renderer *renderer, const SDL_Rect *clip)
{
	if (!Scene.open)
		return;
	SDL_RenderSetScale(renderer, Scene.scaleX, Scene.scaleY);
	SDL_RenderSetClipRect(renderer, clip);
}

void EndScene(SDL_Renderer *renderer)
{
	if (!Scene.open)
		return;
	Scene.open = false;
	SDL_SetTextureBlendMode(Scene.full, SDL_BLENDMODE_NONE);
	// Only the water on the screen looks through the smaller pictures and the far view.
	const bool wet = LensWet();
	if (wet) {
		SDL_SetTextureBlendMode(Scene.quarter, SDL_BLENDMODE_NONE);
		SDL_SetRenderTarget(renderer, Scene.quarter);
		SDL_RenderCopy(renderer, Scene.full, nullptr, nullptr);
		SDL_SetRenderTarget(renderer, Scene.eighth);
		SDL_RenderCopy(renderer, Scene.quarter, nullptr, nullptr);
		// What is bright in the town: the picture times itself.
		SDL_SetRenderTarget(renderer, Scene.lamps);
		SDL_SetTextureBlendMode(Scene.eighth, SDL_BLENDMODE_NONE);
		SDL_RenderCopy(renderer, Scene.eighth, nullptr, nullptr);
		SDL_SetTextureBlendMode(Scene.eighth, SDL_BLENDMODE_MOD);
		SDL_RenderCopy(renderer, Scene.eighth, nullptr, nullptr);
		SDL_SetTextureBlendMode(Scene.eighth, SDL_BLENDMODE_NONE);
		// The far view: the town's lights small, under a band of the night sky (which lightning lights).
		{
			const weather::State &sky = weather::Current();
			const std::array<float, 3> tint = atmosphere::Colour("rain_colour", { 0.74F, 0.82F, 0.95F });
			const float bright = std::clamp(atmosphere::Value("lens_sky", 0.34F) + 0.6F * sky.flash, 0.F, 1.F);
			int farWidth = 1;
			int farHeight = 1;
			SDL_QueryTexture(Scene.far, nullptr, nullptr, &farWidth, &farHeight);
			const int town = std::max(static_cast<int>(static_cast<float>(farHeight) / (1 + LensSkyBand) + 0.5F), 1);
			const SDL_Rect below { 0, farHeight - town, farWidth, town };
			SDL_SetTextureBlendMode(Scene.lamps, SDL_BLENDMODE_NONE);
			SDL_SetRenderTarget(renderer, Scene.far);
			// (The sky is lightest overhead and darkens towards the roofs.)
			const SDL_Color high { LensByte(tint[0] * bright), LensByte(tint[1] * bright), LensByte(tint[2] * bright), 255 };
			const float dim = bright * 0.6F;
			const SDL_Color low { LensByte(tint[0] * dim), LensByte(tint[1] * dim), LensByte(tint[2] * dim), 255 };
			const float right = static_cast<float>(farWidth);
			const float horizon = static_cast<float>(farHeight - town);
			const std::array<SDL_Vertex, 4> band { { { { 0, 0 }, high, { 0, 0 } }, { { right, 0 }, high, { 0, 0 } }, { { right, horizon }, low, { 0, 0 } }, { { 0, horizon }, low, { 0, 0 } } } };
			const std::array<int, 6> corners { 0, 1, 2, 0, 2, 3 };
			SDL_BlendMode before = SDL_BLENDMODE_NONE;
			SDL_GetRenderDrawBlendMode(renderer, &before);
			SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_NONE);
			SDL_RenderGeometry(renderer, nullptr, band.data(), 4, corners.data(), 6);
			// Below it the wet ground, which gives back a little of the sky's light, and the town's lamps on that. (They are
			// small and far off: shrunk this much they would all but vanish, so they are laid on several times over.)
			const float ground = bright * std::clamp(atmosphere::Value("lens_ground", 0.32F), 0.F, 1.F);
			SDL_SetRenderDrawColor(renderer, LensByte(tint[0] * ground), LensByte(tint[1] * ground), LensByte(tint[2] * ground), 255);
			SDL_RenderFillRect(renderer, &below);
			const int lamps = std::clamp(static_cast<int>(atmosphere::Value("lens_lamps", 3.F)), 0, 8);
			SDL_SetTextureBlendMode(Scene.lamps, SDL_BLENDMODE_ADD);
			for (int i = 0; i < lamps; i++)
				SDL_RenderCopy(renderer, Scene.lamps, nullptr, &below);
			SDL_SetTextureBlendMode(Scene.lamps, SDL_BLENDMODE_NONE);
			SDL_SetRenderDrawBlendMode(renderer, before);
		}
	}
	// (The window takes back its own scale and size here.) The picture goes on it at exactly its own size, each of its
	// pixels on one of the window's, so the world is no softer for having gone through it. It is laid down at a scale of
	// 1: its size turned into the UI's pixels and back by the window's scale needn't come out whole.
	SDL_SetRenderTarget(renderer, nullptr);
	SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
	SDL_RenderClear(renderer);
	const SDL_Rect whole { 0, 0, Scene.width, Scene.height };
	SDL_RenderSetScale(renderer, 1, 1);
	SDL_RenderCopy(renderer, Scene.full, nullptr, &whole);
	SDL_RenderSetScale(renderer, Scene.scaleX, Scene.scaleY);
	if (CrackHazeWanted())
		DrawCrackHaze(renderer);
	Scene.fresh = wet;
}

void RenderLens(SDL_Renderer *renderer, Size worldSize, Size logicalSize)
{
	(void)worldSize;
	LensWidth = static_cast<float>(logicalSize.width);
	LensHeight = static_cast<float>(logicalSize.height);
	const bool fresh = Scene.fresh;
	Scene.fresh = false;
	// (Water is a view of the game's picture: on the frame it first lands there is none yet, and it shows from the next.)
	if (renderer == nullptr || !fresh || !LensWet() || logicalSize.width <= 0 || logicalSize.height <= 0)
		return;
	const float knob = std::min(atmosphere::Strength(atmosphere::Knob::Lens) * LensStorm, 3.F);
	const float alpha = std::max(atmosphere::Value("lens_alpha", 1.F), 0.F);
	// Past 1 the water can't get more solid, so its edge and its light get stronger.
	const float strong = std::clamp(alpha, 1.F, 3.F);
	const float unit = LensUnit();
	float scaleX = 1;
	float scaleY = 1;
	SDL_RenderGetScale(renderer, &scaleX, &scaleY);
	LensLook look;
	// A square of the grid is a little under a unit of water, and never finer than the window's own pixels.
	look.cell = std::max(unit * std::clamp(atmosphere::Value("lens_cell", 1.F), 0.5F, 2.F), 1.F / std::max(scaleY, 0.1F));
	look.width = LensWidth;
	look.height = LensHeight;
	look.bend = std::clamp(atmosphere::Value("lens_bend", 12.F), 0.F, 40.F) * unit;
	look.rim = std::clamp(atmosphere::Value("lens_rim", 0.5F) * strong, 0.F, 1.F);
	look.far = LensFarReach * LensHeight;
	look.gain = strong;
	look.full = unit * 3;
	look.film = std::clamp(atmosphere::Value("lens_film", 0.3F), 0.F, 1.F);
	look.seen = std::clamp(alpha * std::min(knob, 1.F), 0.F, 1.F);
	look.soft = look.cell * 1.2F;
	look.speckSoft = std::max(unit * 0.96F, 1.2F / std::max(scaleY, 0.1F));
	// How out of focus the view through the water is: 0 sharp, 1 a little, 2 well out.
	const float blur = atmosphere::Value("lens_blur", 1.F);
	SDL_Texture *view = blur >= 1.5F ? Scene.eighth : (blur >= 0.5F ? Scene.quarter : Scene.full);

	LensSheet &sheet = Sheet;
	const int columns = static_cast<int>(std::ceil(LensWidth / (look.cell * LensTileCells))) + 1;
	const int rows = static_cast<int>(std::ceil(LensHeight / (look.cell * LensTileCells))) + 1;
	if (sheet.cell != look.cell || sheet.columns != columns || sheet.rows != rows) {
		sheet.cell = look.cell;
		sheet.columns = columns;
		sheet.rows = rows;
		sheet.tiles.assign(static_cast<size_t>(columns) * rows, {});
		sheet.touched.clear();
		sheet.touchedBefore.clear();
		sheet.spare.clear();
		for (size_t i = 0; i < sheet.meshes.size(); i++)
			sheet.spare.push_back(static_cast<int>(i));
		sheet.frame = 0;
	}
	uint64_t lookMark = 0;
	for (const float value : { look.cell, look.width, look.height, look.bend, look.rim, look.far, look.film, look.gain, look.full, look.seen, look.soft, look.speckSoft })
		lookMark = LensMix(lookMark + LensBits(value));

	sheet.seen.clear();
	for (const LensWater &piece : LensWaters) {
		if (piece.kind != LensKind::Speck && !piece.panel)
			LensSee(sheet, piece.x, piece.y, piece.r, piece.kind != LensKind::Ghost, piece.kind == LensKind::Thread);
	}
	std::array<LensLobe, 4> lobes;
	for (const LensRun &run : LensRuns) {
		if (!run.live)
			continue;
		LensRunLobes(run, unit, lobes);
		for (const LensLobe &lobe : lobes) {
			// (What has run onto a panel is drawn over it: RenderLensOverUi.)
			if (!run.panel || !LensOnPanel(lobe.x, lobe.y))
				LensSee(sheet, lobe.x, lobe.y, lobe.r, false);
		}
	}
	// The lines of water dammed along the panels' top edges: a row of lobes that the sheet runs together into one low
	// ridge lying in the corner, fattest in its middle, quivering a moment when water comes in or goes over.
	for (const LensLedge &ledge : LensLedges) {
		if (!ledge.live)
			continue;
		const float high = LensLedgeHeight(ledge, unit);
		const int count = std::clamp(static_cast<int>(std::ceil(ledge.spread * 2 / (high * 1.1F))) + 1, 2, 28);
		for (int i = 0; i < count; i++) {
			const float t = -1 + 2 * static_cast<float>(i) / static_cast<float>(count - 1);
			const float x = ledge.x + t * ledge.spread;
			const float wobble = 1 + 0.07F * (LensDrift(ledge.seed, static_cast<float>(i) * 0.7F) - 0.5F) + 0.1F * ledge.quiver * std::sin(ledge.age * 26 + static_cast<float>(i) * 1.7F);
			const float r = high * (0.4F + 0.6F * std::sqrt(std::max(1 - t * t, 0.F))) * wobble;
			LensSee(sheet, x, ledge.y - r * 0.6F, r, ledge.quiver < 0.04F);
		}
	}
	LensBuild(sheet, look, lookMark);
	// The droplets by themselves: the bigger ones first, then the smallest, of which only the light is drawn.
	for (const LensWater &piece : LensWaters) {
		if (piece.kind == LensKind::Speck && !piece.panel && piece.r >= unit * LensSpeckBends)
			LensDrawSpeck(sheet, look, piece, 8);
	}
	const int bending = static_cast<int>(sheet.indices.size());
	for (const LensWater &piece : LensWaters) {
		if (piece.kind == LensKind::Speck && !piece.panel && piece.r < unit * LensSpeckBends)
			LensDrawSpeck(sheet, look, piece, 6);
	}
	if (!sheet.indices.empty()) {
		if (bending > 0) {
			SDL_SetTextureBlendMode(view, SDL_BLENDMODE_BLEND);
			SDL_RenderGeometry(renderer, view, sheet.glass.data(), static_cast<int>(sheet.glass.size()), sheet.indices.data(), bending);
			SDL_SetTextureBlendMode(view, SDL_BLENDMODE_NONE);
		}
		if (look.gain > 0) {
			SDL_SetTextureBlendMode(Scene.far, SDL_BLENDMODE_ADD);
			SDL_RenderGeometry(renderer, Scene.far, sheet.light.data(), static_cast<int>(sheet.light.size()), sheet.indices.data(), static_cast<int>(sheet.indices.size()));
			SDL_SetTextureBlendMode(Scene.far, SDL_BLENDMODE_NONE);
		}
	}
}

namespace {

/**
 * @brief Water on the panels is drawn in two passes over the UI: what darkens the panel where it is wet (multiplied in:
 * 255 leaves it as it is) and the light the water catches (added).
 */
struct LensPanelPaint {
	std::vector<SDL_Vertex> shade;
	std::vector<SDL_Vertex> shine;
};

SDL_Color LensShadeColour(float dark)
{
	const uint8_t keep = LensByte(1 - std::clamp(dark, 0.F, 0.9F));
	return { keep, keep, keep, 255 };
}

SDL_Color LensShineColour(SDL_Color light, float alpha)
{
	light.a = LensByte(alpha);
	return light;
}

/**
 * @brief A round patch, as rings of corners from its middle out: each ring at a share of the radii with its own colour,
 * the colours blending smoothly between them.
 */
void LensRings(std::vector<SDL_Vertex> &out, float x, float y, float rx, float ry, std::initializer_list<std::pair<float, SDL_Color>> rings)
{
	constexpr int Sides = 14;
	static const std::array<std::array<float, 2>, Sides> Round = [] {
		std::array<std::array<float, 2>, Sides> round {};
		for (int n = 0; n < Sides; n++)
			round[n] = { std::cos(2 * Pi * static_cast<float>(n) / Sides), std::sin(2 * Pi * static_cast<float>(n) / Sides) };
		return round;
	}();
	const auto at = [&](int n, float share, SDL_Color colour) { return SDL_Vertex { { x + Round[n % Sides][0] * rx * share, y + Round[n % Sides][1] * ry * share }, colour, { 0, 0 } }; };
	const std::pair<float, SDL_Color> *inner = nullptr;
	for (const std::pair<float, SDL_Color> &ring : rings) {
		if (inner != nullptr) {
			for (int n = 0; n < Sides; n++) {
				if (inner->first <= 0) {
					out.insert(out.end(), { at(n, 0, inner->second), at(n, ring.first, ring.second), at(n + 1, ring.first, ring.second) });
				} else {
					const SDL_Vertex a1 = at(n, inner->first, inner->second);
					const SDL_Vertex a2 = at(n + 1, inner->first, inner->second);
					const SDL_Vertex b1 = at(n, ring.first, ring.second);
					const SDL_Vertex b2 = at(n + 1, ring.first, ring.second);
					out.insert(out.end(), { a1, b1, b2, a1, b2, a2 });
				}
			}
		}
		inner = &ring;
	}
}

/**
 * @brief A bead of water standing on a panel. On a hard surface a bead is a little lens: the surface under it shows
 * through a shade darker, its rim is darker still (there the light is bent away), the sky shines in a small bright spot
 * high on its dome, and the light it gathers falls through it as a soft glow on the surface at its foot.
 */
void LensBead(LensPanelPaint &paint, float x, float y, float r, float seen, SDL_Color light)
{
	LensRings(paint.shade, x, y, r, r * 0.94F, { { 0.F, LensShadeColour(0.16F * seen) }, { 0.62F, LensShadeColour(0.22F * seen) }, { 0.9F, LensShadeColour(0.42F * seen) }, { 1.F, LensShadeColour(0.3F * seen) }, { 1.22F, LensShadeColour(0) } });
	LensRings(paint.shine, x - r * 0.24F, y - r * 0.36F, r * 0.24F, r * 0.2F, { { 0.F, LensShineColour(light, 0.95F * seen) }, { 0.55F, LensShineColour(light, 0.5F * seen) }, { 1.F, LensShineColour(light, 0) } });
	LensRings(paint.shine, x + r * 0.06F, y + r * 0.46F, r * 0.46F, r * 0.24F, { { 0.F, LensShineColour(light, 0.3F * seen) }, { 1.F, LensShineColour(light, 0) } });
}

/**
 * @brief A strip of wet surface along a line of points, each with its half width and how wet it is there: dark across its
 * middle, fading out at its sides; and, while `gloss` lasts, a thin sheen of sky along its upper-left side.
 */
void LensWetStrip(LensPanelPaint &paint, float ax, float ay, float aw, float aDark, float aGloss, float bx, float by, float bw, float bDark, float bGloss, float nax, float nay, float nbx, float nby, SDL_Color light)
{
	// (A wet track has a fairly sharp edge, where the water stopped spreading: dark nearly all across, then fading quickly.)
	constexpr std::array<float, 5> Across { -1.F, -0.7F, 0.F, 0.7F, 1.F };
	constexpr std::array<float, 5> Wet { 0.F, 0.9F, 1.F, 0.9F, 0.F };
	const auto shadeAt = [&](size_t k, bool b) {
		const float side = Across[k];
		return SDL_Vertex { { b ? bx + nbx * side * bw : ax + nax * side * aw, b ? by + nby * side * bw : ay + nay * side * aw }, LensShadeColour(Wet[k] * (b ? bDark : aDark)), { 0, 0 } };
	};
	for (size_t k = 0; k + 1 < Across.size(); k++)
		paint.shade.insert(paint.shade.end(), { shadeAt(k, false), shadeAt(k, true), shadeAt(k + 1, true), shadeAt(k, false), shadeAt(k + 1, true), shadeAt(k + 1, false) });
	if (aGloss <= 0.004F && bGloss <= 0.004F)
		return;
	// (The sheen lies on the side towards the light, up and to the left, whichever way the strip runs.)
	const float sideA = nax * 1.F + nay * 1.F > 0 ? -1.F : 1.F;
	const float sideB = nbx * 1.F + nby * 1.F > 0 ? -1.F : 1.F;
	const auto shineAt = [&](float share, float alpha, bool b) {
		return SDL_Vertex { { b ? bx + nbx * sideB * share * bw : ax + nax * sideA * share * aw, b ? by + nby * sideB * share * bw : ay + nay * sideA * share * aw }, LensShineColour(light, alpha), { 0, 0 } };
	};
	// (A broad soft sheen, brightest a third of the way out: water's surface bulges and catches the sky over its width.)
	constexpr std::array<float, 3> Line { -0.2F, 0.35F, 0.9F };
	constexpr std::array<float, 3> Bright { 0.F, 1.F, 0.F };
	for (size_t k = 0; k + 1 < Line.size(); k++)
		paint.shine.insert(paint.shine.end(), { shineAt(Line[k], Bright[k] * aGloss, false), shineAt(Line[k], Bright[k] * bGloss, true), shineAt(Line[k + 1], Bright[k + 1] * bGloss, true), shineAt(Line[k], Bright[k] * aGloss, false), shineAt(Line[k + 1], Bright[k + 1] * bGloss, true), shineAt(Line[k + 1], Bright[k + 1] * aGloss, false) });
}

/**
 * @brief The wet tracks down the panels. Each point is drawn joined to the point laid just before it on the same track,
 * if it is still wet: where one has dried, the track is broken. A track narrows as it dries and its ends taper.
 */
void LensDrawTrails(LensPanelPaint &paint, float dark, float seen, SDL_Color light, float unit)
{
	const size_t count = LensTrail.size();
	if (count == 0)
		return;
	static std::vector<int> before;
	static std::vector<int> after;
	static std::vector<std::pair<uint16_t, int>> last;
	before.assign(count, -1);
	after.assign(count, -1);
	last.clear();
	for (size_t i = 0; i < count; i++) {
		const LensTrailPoint &point = LensTrail[i];
		auto found = std::find_if(last.begin(), last.end(), [&](const std::pair<uint16_t, int> &entry) { return entry.first == point.trail; });
		if (found == last.end()) {
			last.emplace_back(point.trail, static_cast<int>(i));
			continue;
		}
		if (LensTrail[found->second].step + 1 == point.step) {
			before[i] = found->second;
			after[found->second] = static_cast<int>(i);
		}
		found->second = static_cast<int>(i);
	}
	const auto width = [&](int i) {
		const LensTrailPoint &point = LensTrail[i];
		if (!LensOnPanel(point.x, point.y))
			return 0.F;
		const float t = point.age / point.life;
		const float ends = before[i] >= 0 && after[i] >= 0 ? 1.F : 0.45F;
		return point.w * (1 - t * t) * ends;
	};
	const auto wetness = [&](int i) {
		const float t = LensTrail[i].age / LensTrail[i].life;
		return dark * seen * (0.6F + 0.4F * (1 - t));
	};
	// A fresh film shines; within a few seconds it has soaked in and lies dull.
	const auto gloss = [&](int i) {
		const float fresh = std::max(1 - LensTrail[i].age / 3500.F, 0.F);
		return 0.26F * seen * fresh * fresh;
	};
	const auto normal = [&](int i, float &nx, float &ny) {
		const int a = before[i] >= 0 ? before[i] : i;
		const int b = after[i] >= 0 ? after[i] : i;
		float dx = LensTrail[b].x - LensTrail[a].x;
		float dy = LensTrail[b].y - LensTrail[a].y;
		const float length = std::sqrt(dx * dx + dy * dy);
		if (length < 0.001F) {
			dx = 0;
			dy = 1;
		} else {
			dx /= length;
			dy /= length;
		}
		nx = -dy;
		ny = dx;
	};
	for (size_t i = 0; i < count; i++) {
		const int b = static_cast<int>(i);
		const int a = before[b];
		if (a < 0) {
			// A patch of one point: a small round wet spot.
			if (after[b] < 0) {
				const float w = width(b);
				if (w > 0.3F)
					LensRings(paint.shade, LensTrail[b].x, LensTrail[b].y, w, w * 1.2F, { { 0.F, LensShadeColour(wetness(b)) }, { 0.55F, LensShadeColour(wetness(b) * 0.85F) }, { 1.F, LensShadeColour(0) } });
			}
			continue;
		}
		const float wa = width(a);
		const float wb = width(b);
		if (wa <= 0.2F && wb <= 0.2F)
			continue;
		float nax;
		float nay;
		float nbx;
		float nby;
		normal(a, nax, nay);
		normal(b, nbx, nby);
		LensWetStrip(paint, LensTrail[a].x, LensTrail[a].y, wa, wetness(a), gloss(a), LensTrail[b].x, LensTrail[b].y, wb, wetness(b), gloss(b), nax, nay, nbx, nby, light);
	}
	(void)unit;
}

/**
 * @brief The line of water dammed along a panel's top edge, where it meets the panel: the ridge itself lies on the glass
 * (RenderLens), but the very edge of the panel under it is wet, and the thin line where the water climbs onto it catches
 * the sky.
 */
void LensDrawLedge(LensPanelPaint &paint, const LensLedge &ledge, float dark, float seen, SDL_Color light, float unit)
{
	const float half = ledge.spread * 0.95F;
	const float deep = unit * 2.4F;
	const float y = ledge.y;
	const auto v = [](float x, float y, SDL_Color c) { return SDL_Vertex { { x, y }, c, { 0, 0 } }; };
	// The wet edge: darkest at the top, along the middle of the line, fading down the face and out to the line's ends.
	const SDL_Color none = LensShadeColour(0);
	const SDL_Color wet = LensShadeColour(dark * seen * 0.9F);
	const float xs[4] = { ledge.x - half, ledge.x - half * 0.5F, ledge.x + half * 0.5F, ledge.x + half };
	for (int k = 0; k < 3; k++) {
		const SDL_Color left = k == 0 ? none : wet;
		const SDL_Color right = k == 2 ? none : wet;
		paint.shade.insert(paint.shade.end(), { v(xs[k], y, left), v(xs[k + 1], y, right), v(xs[k + 1], y + deep, none), v(xs[k], y, left), v(xs[k + 1], y + deep, none), v(xs[k], y + deep, none) });
	}
	// The ridge of water itself, seen against the dark beyond it: a thin dark line along its top (there it looks down at
	// the dark ground) and under it a soft bright band where its rounded front catches the sky, brighter for a moment
	// when water comes in. Both follow its profile, low at its ends and highest in its middle.
	const float high = LensLedgeHeight(ledge, unit);
	constexpr int Pieces = 10;
	const auto band = [&](std::vector<SDL_Vertex> &out, float middle, float thick, SDL_Color on, SDL_Color off) {
		for (int k = 0; k < Pieces; k++) {
			const float t0 = -1 + 2 * static_cast<float>(k) / Pieces;
			const float t1 = -1 + 2 * static_cast<float>(k + 1) / Pieces;
			const float p0 = 0.4F + 0.6F * std::sqrt(std::max(1 - t0 * t0, 0.F));
			const float p1 = 0.4F + 0.6F * std::sqrt(std::max(1 - t1 * t1, 0.F));
			const float x0 = ledge.x + t0 * ledge.spread;
			const float x1 = ledge.x + t1 * ledge.spread;
			const float y0 = y - middle * high * p0;
			const float y1 = y - middle * high * p1;
			const float h0 = thick * high * p0;
			const float h1 = thick * high * p1;
			const SDL_Color c0 = k == 0 ? off : on;
			const SDL_Color c1 = k == Pieces - 1 ? off : on;
			out.insert(out.end(), { v(x0, y0 - h0, off), v(x1, y1 - h1, off), v(x1, y1, c1), v(x0, y0 - h0, off), v(x1, y1, c1), v(x0, y0, c0) });
			out.insert(out.end(), { v(x0, y0, c0), v(x1, y1, c1), v(x1, y1 + h1, off), v(x0, y0, c0), v(x1, y1 + h1, off), v(x0, y0 + h0, off) });
		}
	};
	band(paint.shade, 1.55F, 0.32F, LensShadeColour(0.3F * seen), LensShadeColour(0));
	band(paint.shine, 0.75F, 0.42F, LensShineColour(light, seen * (0.5F + 0.25F * std::min(ledge.quiver, 1.F))), LensShineColour(light, 0));
}

/**
 * @brief Water running down a panel's face now: a rivulet, its rounded head in front and a narrowing neck behind, darker
 * than the wet track under it (there is more water in it) and glossy all along, with the head a bead of its own.
 */
void LensDrawRivulet(LensPanelPaint &paint, const LensRun &run, float dark, float seen, SDL_Color light, float unit)
{
	constexpr std::array<float, 6> Back { 0.F, 0.6F, 1.3F, 2.1F, 3.F, 4.F };
	constexpr std::array<float, 6> Wide { 0.82F, 0.74F, 0.6F, 0.46F, 0.34F, 0.22F };
	const float stretch = LensRunStretch(run, unit);
	std::array<float, 6> xs;
	std::array<float, 6> ys;
	for (size_t k = 0; k < Back.size(); k++)
		LensRunBehind(run, run.shown * Back[k] * (0.6F + stretch), xs[k], ys[k]);
	const auto normalAt = [&](size_t k, float &nx, float &ny) {
		const size_t a = k == 0 ? 0 : k - 1;
		const size_t b = k + 1 < Back.size() ? k + 1 : k;
		float dx = xs[a] - xs[b];
		float dy = ys[a] - ys[b];
		const float length = std::sqrt(dx * dx + dy * dy);
		if (length < 0.001F) {
			dx = 0;
			dy = 1;
		} else {
			dx /= length;
			dy /= length;
		}
		nx = -dy;
		ny = dx;
	};
	for (size_t k = 0; k + 1 < Back.size(); k++) {
		if (!LensOnPanel(xs[k], ys[k]) || !LensOnPanel(xs[k + 1], ys[k + 1]))
			continue;
		float nax;
		float nay;
		float nbx;
		float nby;
		normalAt(k, nax, nay);
		normalAt(k + 1, nbx, nby);
		LensWetStrip(paint, xs[k], ys[k], run.shown * Wide[k], dark * seen * 1.25F, 0.4F * seen, xs[k + 1], ys[k + 1], run.shown * Wide[k + 1], dark * seen * 1.25F, 0.4F * seen, nax, nay, nbx, nby, light);
	}
	if (LensOnPanel(run.x, run.y))
		LensBead(paint, run.x, run.y, run.shown * 0.9F, seen, light);
	if (run.hanging) {
		// Wrapped round the lower edge: a bright line along it where the water bends round.
		const float half = run.shown * 1.1F;
		const auto v = [](float x, float y, SDL_Color c) { return SDL_Vertex { { x, y }, c, { 0, 0 } }; };
		const SDL_Color off = LensShineColour(light, 0);
		const SDL_Color on = LensShineColour(light, 0.4F * seen);
		const float y = run.bottom;
		paint.shine.insert(paint.shine.end(), { v(run.x - half, y - 1.5F, off), v(run.x, y - 1.5F, off), v(run.x, y, on), v(run.x - half, y - 1.5F, off), v(run.x, y, on), v(run.x - half, y, off) });
		paint.shine.insert(paint.shine.end(), { v(run.x, y - 1.5F, off), v(run.x + half, y - 1.5F, off), v(run.x + half, y, off), v(run.x, y - 1.5F, off), v(run.x + half, y, off), v(run.x, y, on) });
	}
}

} // namespace

void RenderLensOverUi(SDL_Renderer *renderer)
{
	if (renderer == nullptr || !LensWet() || LensWidth <= 0)
		return;
	const float knob = std::min(atmosphere::Strength(atmosphere::Knob::Lens) * LensStorm, 3.F);
	if (knob <= 0)
		return;
	const float seen = std::clamp(std::max(atmosphere::Value("lens_alpha", 1.F), 0.F) * std::min(knob, 1.F), 0.F, 1.F) * std::clamp(atmosphere::Value("lens_panels", 1.F), 0.F, 2.F);
	if (seen <= 0)
		return;
	const float unit = LensUnit();
	// How much darker a panel is where it is wet (stone and old paint darken by about a third).
	const float dark = 0.3F * std::clamp(atmosphere::Value("lens_wet", 1.F), 0.F, 2.5F);
	const std::array<float, 3> tint = atmosphere::Colour("rain_colour", { 0.74F, 0.82F, 0.95F });
	const float bright = std::clamp(atmosphere::Value("lens_sky", 0.34F) + 0.6F * weather::Current().flash, 0.F, 1.F) * 1.9F;
	const SDL_Color light { LensByte(tint[0] * bright), LensByte(tint[1] * bright), LensByte(tint[2] * bright), 255 };
	static LensPanelPaint paint;
	paint.shade.clear();
	paint.shine.clear();
	LensDrawTrails(paint, dark, seen, light, unit);
	for (const LensLedge &ledge : LensLedges) {
		if (ledge.live)
			LensDrawLedge(paint, ledge, dark, seen, light, unit);
	}
	for (const LensRun &run : LensRuns) {
		if (run.live && run.panel)
			LensDrawRivulet(paint, run, dark, seen, light, unit);
	}
	for (const LensWater &piece : LensWaters) {
		if (piece.panel && piece.r > 0.3F && LensOnPanel(piece.x, piece.y))
			LensBead(paint, piece.x, piece.y, piece.r, seen, light);
	}
	if (paint.shade.empty() && paint.shine.empty())
		return;
	SDL_BlendMode before = SDL_BLENDMODE_NONE;
	SDL_GetRenderDrawBlendMode(renderer, &before);
	if (!paint.shade.empty()) {
		SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_MOD);
		SDL_RenderGeometry(renderer, nullptr, paint.shade.data(), static_cast<int>(paint.shade.size()), nullptr, 0);
	}
	if (!paint.shine.empty()) {
		SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_ADD);
		SDL_RenderGeometry(renderer, nullptr, paint.shine.data(), static_cast<int>(paint.shine.size()), nullptr, 0);
	}
	SDL_SetRenderDrawBlendMode(renderer, before);
}
#else
bool BeginScene(SDL_Renderer *, Size)
{
	return false;
}

void RenderLensOverUi(SDL_Renderer *)
{
}

void ResumeScene(SDL_Renderer *, const SDL_Rect *)
{
}

void EndScene(SDL_Renderer *)
{
}

void RenderLens(SDL_Renderer *, Size, Size logicalSize)
{
	LensWidth = static_cast<float>(logicalSize.width);
	LensHeight = static_cast<float>(logicalSize.height);
}
#endif

#if SDL_VERSION_ATLEAST(2, 0, 18)
namespace {

/**
 * @brief The fire down in the Hell crack (EmitHellCrack): its hot parts glow on the floor, more and less in a slow
 * swell that rolls along it, white-hot at the heart of the swell, and a wide dull red round it all. On the floor, so
 * whoever stands on it hides it (DrawFloorShafts).
 */
void DrawHellCrack(Batch &batch)
{
	const float strength = atmosphere::Strength(atmosphere::Knob::HellCrack);
	if (strength <= 0 || leveltype != DTYPE_TOWN || !HellCrack.found)
		return;
	const HellCrackState &crack = HellCrack;
	const float s = std::min(strength, 2.5F) * atmosphere::Value("crack_glow", 1);
	const float wide = crack.half + 26;
	SoftOvalDisc(batch, crack.middle, wide, wide * 0.5F, { 150, 26, 6 }, 0.05F * s * (1 + 0.8F * crack.surge));
	for (const CrackHeat &h : crack.hot) {
		const float glow = CrackGlow(h.along, crack.surge) * h.heat * s;
		SoftOvalDisc(batch, h.at, 11, 5.5F, { 255, 70, 14 }, 0.16F * glow);
		SoftOvalDisc(batch, h.at, 5.5F, 2.8F, { 255, 150, 50 }, 0.21F * glow);
		const float roll = std::max(CrackGlow(h.along, crack.surge) - 1.F, 0.F);
		if (roll > 0.02F)
			SoftOvalDisc(batch, h.at, 3.2F, 1.6F, { 255, 225, 160 }, 0.45F * roll * roll * h.heat * s);
	}
}

} // namespace
#endif

void DrawFloorShafts(SDL_Renderer *renderer, float toLogical)
{
#if SDL_VERSION_ATLEAST(2, 0, 18)
	static Batch shafts;
	shafts.clear();
	DrawShafts(shafts);
	// The lamps' shine on wet ground lies on the floor the same way. Drawn with the effects, it had to be cut away where
	// people and walls stand, a pass over the floor's pixels each frame for as long as the ground stayed wet: some 2 ms a
	// frame on Curtis's computer (2026-11-15 play log: 67 fps dry, 58 in and after rain).
	DrawLightPatches(shafts);
	DrawWetShine(shafts);
	DrawHellCrack(shafts);
	if (shafts.indices.empty())
		return;
	SDL_BlendMode before = SDL_BLENDMODE_NONE;
	SDL_GetRenderDrawBlendMode(renderer, &before);
	SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_ADD);
	Submit(renderer, shafts, toLogical);
	SDL_SetRenderDrawBlendMode(renderer, before);
#else
	(void)renderer;
	(void)toLogical;
#endif
}
#endif

} // namespace devilution::vfx
