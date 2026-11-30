#include "poe2/crows.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#ifndef USE_SDL3
#ifndef NOSOUND
#include <Aulib/Stream.h>
#endif
#endif

#ifndef NOSOUND
#include "engine/assets.hpp"
#include "engine/sound.h"
#include "engine/sound_defs.hpp"
#include "headless_mode.hpp"
#include "options.h"
#include "utils/soundsample.h"
#endif

#include "diablo.h"
#include "levels/dun_tile.hpp"
#include "levels/dun_tile_data.hpp"
#include "levels/gendung.h"
#include "levels/tile_properties.hpp"
#include "player.h"
#include "poe2/atmosphere.hpp"
#include "poe2/moments.hpp"
#include "poe2/weather.hpp"
#include "utils/str_cat.hpp"

namespace devilution::crows {

namespace {

constexpr float Pi = 3.14159265F;

// ----------------------------------------------------------------------------------------------------------------
// Dice of their own, so nothing here moves the game's.

uint32_t Dice = 0xC0FFEE11U;

float Roll()
{
	Dice ^= Dice << 13;
	Dice ^= Dice >> 17;
	Dice ^= Dice << 5;
	return static_cast<float>(Dice & 0xFFFFFF) / static_cast<float>(0x1000000);
}

float Between(float lo, float hi)
{
	return lo + (hi - lo) * Roll();
}

/** @brief A number from 0 to 1 out of whole numbers, the same each time. */
float Hash(uint32_t a, uint32_t b, uint32_t c = 0)
{
	uint32_t h = a * 0x9E3779B1U ^ (b + 0x7F4A7C15U) * 0x85EBCA6BU ^ (c + 0x165667B1U) * 0xC2B2AE35U;
	h ^= h >> 15;
	h *= 0x2C1B3C6DU;
	h ^= h >> 12;
	h *= 0x297A2D39U;
	h ^= h >> 15;
	return static_cast<float>(h & 0xFFFFFF) / static_cast<float>(0x1000000);
}

// ----------------------------------------------------------------------------------------------------------------
// The numbers, from the Atmosphere table's town rows (crow_...), each with its fallback here.

float Num(std::string_view name, float fallback, float lo, float hi)
{
	return std::clamp(atmosphere::Value(name, fallback), lo, hi);
}

/** @brief How fast a crow flies, in tiles a second. */
float Speed() { return Num("crow_speed", 3.4F, 1.F, 8.F); }
/** @brief How high it flies when it is going somewhere, in game pixels. */
float Cruise() { return Num("crow_height", 95.F, 40.F, 200.F); }
/** @brief How far from the hero a crow is surely off the screen, in tiles (a wide screen shows nearly 30 to each side). */
constexpr float OutOfSight = 40;
/** @brief How close the hero may come at a walk before a crow on the ground or a perch takes off, in tiles. */
float ScareTiles() { return Num("crow_scare", 4.5F, 1.F, 12.F); }

// ----------------------------------------------------------------------------------------------------------------
// Where they sit: the tops of the town's tall things (roofs, the church, trees, fences, grave stones), found from the
// pieces the town is built of, and open ground.

struct Perch {
	float x;
	float y;
	/** @brief How high its top is above the ground, in game pixels; 0 on the ground. */
	float lift;
	/** @brief Taken by a crow sitting there or on its way. */
	int taken = -1;
};

std::vector<Perch> Perches;
bool Placed = false;

/** @brief For each of a tile's 64 columns of pixels on screen, how high its top pixel stands over the middle of its floor, in game pixels; very low where nothing stands. */
using Tops = std::array<int, 64>;
/** @brief The rows up a tile's column of pieces (8 pieces of 32): which of a column's pixels are drawn, as bits. */
using Column = std::array<uint64_t, 4>;

/** @brief Marks the drawn pixels of one piece (32 wide, its rows from the bottom up) into a tile's 64 columns, `row` pieces up. */
void MarkPiece(LevelCelBlock block, int row, int side, std::array<Column, 64> &columns)
{
	if (!block.hasValue())
		return;
	// Each column of the piece as 32 bits, its bottom row lowest; a piece's rows sit whole in one of a column's words.
	std::array<uint32_t, 32> drawn {};
	switch (block.type()) {
	case TileType::TransparentSquare: {
		// Rows from the bottom up; each a run of signed counts, pixels (above 0) or gaps (below).
		const auto *cels = reinterpret_cast<const uint8_t *>(pDungeonCels.get());
		const uint8_t *src = cels + reinterpret_cast<const uint32_t *>(cels)[block.frame()];
		for (int y = 0; y < 32; y++) {
			int x = 0;
			while (x < 32) {
				const auto v = static_cast<int8_t>(*src++);
				if (v == 0)
					break;
				if (v > 0) {
					for (int i = 0; i < v && x + i < 32; i++)
						drawn[static_cast<size_t>(x + i)] |= uint32_t { 1 } << y;
					src += v;
					x += v;
				} else {
					x -= v;
				}
			}
		}
		break;
	}
	case TileType::LeftTriangle:
	case TileType::RightTriangle:
		return;
	default:
		// Solid (a square; a trapezoid is near enough solid at its top).
		drawn.fill(0xFFFFFFFFU);
		break;
	}
	const size_t word = static_cast<size_t>(row) / 2;
	const int shift = (row % 2) * 32;
	for (size_t x = 0; x < 32; x++)
		columns[static_cast<size_t>(side) * 32 + x][word] |= static_cast<uint64_t>(drawn[x]) << shift;
}

bool Drawn(const Column &column, int bit)
{
	return bit >= 0 && bit < 256 && (column[static_cast<size_t>(bit / 64)] >> (bit % 64) & 1) != 0;
}

/**
 * @brief A tile's tops: the highest drawn pixel of each column, over the middle of its floor. Only where something solid
 * is under it (a thatch ridge, a post, a stone), not the tip of a twig: most of the few pixels below it are drawn too.
 */
void TopsOf(Point tile, Tops &tops, Tops &solid)
{
	tops.fill(-1000);
	solid.fill(-1000);
	if (!InDungeonBounds(tile))
		return;
	const MICROS &micros = DPieceMicros[dPiece[tile.x][tile.y]];
	const int rows = std::min<int>(MicroTileLen / 2, 8);
	std::array<Column, 64> columns {};
	for (int row = 1; row < rows; row++) {
		MarkPiece(micros.mt[row * 2], row, 0, columns);
		MarkPiece(micros.mt[row * 2 + 1], row, 1, columns);
	}
	for (size_t x = 0; x < 64; x++) {
		// The highest drawn pixel, a word at a time.
		int bit = -1;
		for (int word = 3; word >= 0 && bit < 0; word--) {
			const uint64_t bits = columns[x][static_cast<size_t>(word)];
			if (bits != 0)
				bit = word * 64 + static_cast<int>(std::bit_width(bits)) - 1;
		}
		if (bit >= 32) {
			// The first row up starts at the top of the floor, 16 over its middle, and each row after 32 higher (it was
			// put a row too low, and the crows sat just under the peaks: Curtis 2026-11-30).
			tops[x] = bit - 16 + 1;
			int under = 0;
			for (int d = 1; d <= 10; d++)
				under += Drawn(columns[x], bit - d) ? 1 : 0;
			if (under >= 9)
				solid[x] = tops[x];
		}
	}
}

/**
 * @brief Whether a point on screen (game pixels across from the middle of a tile's floor, and up from it) is out in the
 * open: nothing drawn later, in front of it, covers it or the room a crow needs above it.
 */
bool InTheOpen(Point tile, int across, int up, std::vector<Tops> &all, int width)
{
	for (int a = 0; a <= 8; a++) {
		for (int b = 0; b <= 8; b++) {
			if (a + b == 0)
				continue;
			const Point front { tile.x + a, tile.y + b };
			if (!InDungeonBounds(front) || front.x >= width)
				continue;
			const int sx = (a - b) * 32;
			const int sy = (a + b) * 16;
			const Tops &tops = all[static_cast<size_t>(front.x) * MAXDUNY + front.y];
			for (int dx = -6; dx <= 6; dx += 3) {
				const int column = across + dx - sx + 32;
				if (column < 0 || column >= 64)
					continue;
				// Its top on screen, against the perch's: covered if it reaches up past the crow's feet.
				if (tops[static_cast<size_t>(column)] - sy > up - 2)
					return false;
			}
		}
	}
	return true;
}

/**
 * @brief Whether a point on screen (as InTheOpen takes it) is on the outline of whatever it stands on, against what lies
 * behind it: nothing drawn behind it (earlier, higher up the screen), solid or not, reaches up past it there. A roof's
 * ridge, the tip of a gable, the rim of a tower's roof seen against the ground, the top of a statue; not a spot just under
 * a ridge, half way up a roof or in the middle of a broad top, where a black bird is lost against the thatch (Curtis
 * 2026-11-30: right on the peak, near the edge, where it is easily seen).
 */
bool OnTheOutline(Point tile, int across, int up, std::vector<Tops> &all)
{
	for (int a = 0; a <= 8; a++) {
		for (int b = 0; b <= 8; b++) {
			if (a + b == 0)
				continue;
			const Point back { tile.x - a, tile.y - b };
			if (!InDungeonBounds(back))
				continue;
			const int sx = (b - a) * 32;
			const int lift = (a + b) * 16;
			const Tops &tops = all[static_cast<size_t>(back.x) * MAXDUNY + back.y];
			for (int dx = -4; dx <= 4; dx += 2) {
				const int column = across + dx - sx + 32;
				if (column < 0 || column >= 64)
					continue;
				if (tops[static_cast<size_t>(column)] + lift > up + 1)
					return false;
			}
		}
	}
	return true;
}

/**
 * @brief How much a spot stands out: its own top falls away within a crow's length to one side or both (the end of a
 * ridge, a gable's tip, a corner, a post), rather than running on level (the middle of a long wall top).
 */
int Edge(const Tops &tops, int column, int up)
{
	int edge = 0;
	for (const int side : { -1, 1 }) {
		for (int d = 4; d <= 12; d++) {
			const int at = column + side * d;
			if (at < 0 || at >= 64)
				break;
			if (tops[static_cast<size_t>(at)] < up - 8) {
				edge++;
				break;
			}
		}
	}
	return edge;
}

bool Open(Point tile)
{
	return InDungeonBounds(tile) && IsTileNotSolid(tile) && dObject[tile.x][tile.y] == 0;
}

/** @brief The graveyard's tiles, corner to corner: right of the Cathedral (its door 25, 29) on screen, its stones round
 * 26..40, 10..16, the crypt's grave (36, 24) and the Catacombs' way down (49, 21) at its far edge. */
constexpr Point GraveyardFrom { 24, 4 };
constexpr Point GraveyardTo { 52, 32 };
/** @brief The statue over the Crypt's way down, at the graveyard's edge: a crow sits right on its top, the round of its
 * head or the ball on a post (Curtis 2026-11-30), though the rest of it stands up behind. Its pieces are those
 * TownOpenGrave and TownCloseGrave lay, 34..37, 21..24. */
constexpr Point StatueFrom { 33, 20 };
constexpr Point StatueTo { 38, 25 };

void FindPerches()
{
	Perches.clear();
	Placed = true;
	const int x0 = std::max<int>(dminPosition.x, 1);
	const int y0 = std::max<int>(dminPosition.y, 1);
	const int x1 = std::min<int>(dmaxPosition.x, MAXDUNX - 2);
	const int y1 = std::min<int>(dmaxPosition.y, MAXDUNY - 2);
	Tops none;
	none.fill(-1000);
	std::vector<Tops> all(static_cast<size_t>(MAXDUNX) * MAXDUNY, none);
	std::vector<Tops> solids(static_cast<size_t>(MAXDUNX) * MAXDUNY, none);
	// Worked out once a kind of piece: the town is built of the same few over and over.
	std::vector<int> made(MAXTILES, -1);
	std::vector<std::pair<Tops, Tops>> kinds;
	for (int x = x0; x <= std::min(x1 + 8, MAXDUNX - 1); x++) {
		for (int y = y0; y <= std::min(y1 + 8, MAXDUNY - 1); y++) {
			const uint16_t piece = dPiece[x][y];
			if (piece >= MAXTILES)
				continue;
			if (made[piece] < 0) {
				made[piece] = static_cast<int>(kinds.size());
				kinds.emplace_back();
				TopsOf({ x, y }, kinds.back().first, kinds.back().second);
			}
			all[static_cast<size_t>(x) * MAXDUNY + y] = kinds[static_cast<size_t>(made[piece])].first;
			solids[static_cast<size_t>(x) * MAXDUNY + y] = kinds[static_cast<size_t>(made[piece])].second;
		}
	}
	const float sink = std::clamp(atmosphere::Value("crow_perch_sink", 2.F), 0.F, 16.F);
	// Only up high, where a bird sits (Curtis 2026-11-30): roof peaks and trees, not grave stones, fences or low walls.
	const int lowest = static_cast<int>(std::clamp(atmosphere::Value("crow_perch_min", 84.F), 0.F, 160.F));
	// The tops of things: a roof's ridge, a post, a grave stone, a wall; flat for the width of a crow's feet, and nothing
	// in front of it.
	for (int x = x0; x <= x1; x++) {
		for (int y = y0; y <= y1; y++) {
			const Point tile { x, y };
			// The graveyard by the Cathedral, with the Catacombs' way down at its edge (Curtis 2026-11-30): grave stones
			// and the low stones round it are good there too, and the Crypt's statue. Its carving is too fine to count as
			// solid, so its tops are all it draws.
			const bool graveyard = x >= GraveyardFrom.x && x <= GraveyardTo.x && y >= GraveyardFrom.y && y <= GraveyardTo.y;
			const bool statue = x >= StatueFrom.x && x <= StatueTo.x && y >= StatueFrom.y && y <= StatueTo.y;
			const Tops &tops = (statue ? all : solids)[static_cast<size_t>(x) * MAXDUNY + y];
			// Every spot flat enough for a crow's feet, best first: the highest, and one standing out at an edge over one
			// in the middle of a level run; the first that is out in the open and on the outline.
			const int floor = graveyard ? 36 : std::max(lowest, 56);
			const int half = graveyard ? 2 : 3;
			std::vector<std::pair<int, int>> spots;
			for (int column = 6; column < 58; column++) {
				const int up = tops[static_cast<size_t>(column)];
				if (up <= floor)
					continue;
				// Flat for the width of a crow's feet; a grave stone's or a statue's top is narrower and a little rounded.
				bool flat = true;
				for (int dx = -half; dx <= half; dx++) {
					if (std::abs(tops[static_cast<size_t>(column + dx)] - up) > (statue ? 4 : graveyard ? 3 : 2))
						flat = false;
				}
				// And the top there: nothing of its own higher right beside it, so not the side of a ridge or a dome.
				for (int dx = -5; dx <= 5 && flat; dx++) {
					if (tops[static_cast<size_t>(std::clamp(column + dx, 0, 63))] > up + 3)
						flat = false;
				}
				if (flat)
					spots.emplace_back(up + 6 * Edge(tops, column, up), column);
			}
			std::sort(spots.begin(), spots.end(), std::greater<>());
			int best = -1;
			int bestUp = 0;
			for (size_t k = 0; k < spots.size() && k < 12; k++) {
				const int column = spots[k].second;
				const int up = tops[static_cast<size_t>(column)];
				// Against what is behind it; but a grave stone or a low stone in the graveyard may have the church behind
				// it, and the statue its own wings.
				const bool anyBack = statue || (graveyard && up < 90);
				if (!InTheOpen(tile, column - 32, up, all, x1 + 1) || (!anyBack && !OnTheOutline(tile, column - 32, up, all)))
					continue;
				best = column;
				bestUp = up;
				break;
			}
			if (best < 0)
				continue;
			const int across = best - 32;
			// Not every one: spaced out, and a few left free so the town isn't lined with them.
			bool near = false;
			for (const Perch &other : Perches) {
				if (std::abs(other.x - static_cast<float>(x)) + std::abs(other.y - static_cast<float>(y)) < (graveyard ? 2.5F : 4.F))
					near = true;
			}
			if (near || (!graveyard && Hash(static_cast<uint32_t>(x), static_cast<uint32_t>(y), 77) < 0.3F))
				continue;
			// Across the screen at the same depth: half a column each way along x and back along y.
			const float shift = static_cast<float>(across) / 64;
			Perches.push_back({ static_cast<float>(x) + shift, static_cast<float>(y) - shift, static_cast<float>(bestUp) - sink });
		}
	}
}

/** @brief Open ground for a crow to come down on: far enough from the hero and anyone standing about. */
bool GoodGround(Point tile, Point hero)
{
	if (!Open(tile) || hero.WalkingDistance(tile) < 7)
		return false;
	for (int dx = -1; dx <= 1; dx++) {
		for (int dy = -1; dy <= 1; dy++) {
			const Point near = tile + Displacement { dx, dy };
			if (!InDungeonBounds(near) || dMonster[near.x][near.y] != 0 || dPlayer[near.x][near.y] != 0 || !IsTileNotSolid(near))
				return false;
		}
	}
	return true;
}

// ----------------------------------------------------------------------------------------------------------------
// The crows.

enum class State : uint8_t {
	/** Out of town, not drawn; comes back when it is time. */
	Away,
	/** Sitting on a perch or standing on the ground. */
	Sitting,
	/** Going up into the air. */
	TakingOff,
	/** In the air, after its goal. */
	Flying,
	/** Coming down onto its perch. */
	Landing,
};

enum class Goal : uint8_t {
	/** To a perch or a spot of ground. */
	Settle,
	/** Round and round a spot for a while. */
	Wheel,
	/** After the hero, a little behind and above, for a while. */
	Trail,
	/** Out of town. */
	Leave,
};

struct Crow {
	uint32_t id;
	State state = State::Away;
	Goal goal = Goal::Settle;
	float x = 0;
	float y = 0;
	float lift = 0;
	/** @brief Which way it is heading on the ground plane, in radians (0 along +x). */
	float heading = 0;
	/** @brief The way it faces on screen. */
	int way = 0;
	/** @brief Where it is going (its perch, the spot it wheels round, the way out). */
	float tx = 0;
	float ty = 0;
	float tlift = 0;
	int perch = -1;
	/** @brief Time left at what it is doing, in milliseconds. */
	float left = 0;
	/** @brief Time left before it does the next small thing where it sits (peck, hop, caw, look round). */
	float fidget = 0;
	/** @brief A delay before it takes off (a flock goes up one after the other, not as one). */
	float startle = -1;
	/** @brief The goal it takes off for. */
	Goal next = Goal::Settle;
	Anim anim = Anim::Stand;
	float animTime = 0;
	float animLength = 1;
	/** @brief Wings beating or held: the time left at it. */
	float beat = 0;
	bool gliding = false;
	/** @brief Where a landing or a hop starts from. */
	float fromX = 0;
	float fromY = 0;
	float fromLift = 0;
	/** @brief The wheel's direction, +1 or -1, and how far round it is. */
	float turn = 1;
	float round = 0;
};

std::vector<Crow> Crows;
std::vector<Sprite> Frame;
bool Drawable = false;
/** @brief Time since it stopped raining (or a large number); they come back only after a while. */
float DryFor = 1e9F;
/** @brief Time before the next crow out of town comes back. */
float ReturnIn = 0;
/** @brief Time before the next caw may be heard: never a racket. */
float CawQuiet = 0;
float SinceTrail = 1e9F;

bool InTown()
{
	return leveltype == DTYPE_TOWN && !setlevel;
}

float Strength()
{
	return std::min(atmosphere::Strength(atmosphere::Knob::Crows), 3.F);
}

bool Raining()
{
	const weather::State &sky = weather::Current();
	return sky.kind != weather::Kind::Clear && sky.strength > Num("crow_rain", 0.12F, 0.F, 1.F);
}

Point HeroTile()
{
	return MyPlayer->position.tile;
}

float HeroDistance(float x, float y)
{
	const Point hero = HeroTile();
	return std::hypot(x - static_cast<float>(hero.x), y - static_cast<float>(hero.y));
}

/** @brief The way it faces on screen for a heading on the ground plane (a step along x goes right and down). */
int WayOf(float heading)
{
	const float dx = std::cos(heading);
	const float dy = std::sin(heading);
	const float sx = (dx - dy) * 32;
	const float sy = (dx + dy) * 16;
	const float angle = std::atan2(sy, sx) * 180 / Pi;
	return (static_cast<int>(std::lround((angle - 90) / (360.F / Ways))) % Ways + Ways) % Ways;
}

void Play(Crow &crow, Anim anim, float length)
{
	crow.anim = anim;
	crow.animTime = 0;
	crow.animLength = std::max(length, 1.F);
}

// --- Sound --------------------------------------------------------------------------------------------------------
// A caw now and then, from real recordings the player puts in the game's own folder (assets\sounds\crow1.wav to
// crow8.wav, or .mp3); with none there is no sound. No wing beats (Curtis 2026-11-29).

#ifndef NOSOUND
constexpr int MaxCaws = 8;
std::array<std::unique_ptr<SoundSample>, MaxCaws> Caws;
int CawCount = 0;
bool CawsMade = false;
int LastCaw = -1;

void MakeCaws()
{
	if (CawsMade)
		return;
	CawsMade = true;
	for (int i = 0; i < MaxCaws; i++) {
		for (const std::string_view folder : { "sounds\\" }) {
			bool found = false;
			for (const std::string_view ending : { ".wav", ".mp3" }) {
				const std::string path = StrCat(folder, "crow", i + 1, ending);
				if (!FindAsset(path).ok())
					continue;
				auto sample = std::make_unique<SoundSample>();
				if (sample->SetChunkStream(path, ending == ".mp3", /*logErrors=*/true) == 0) {
					Caws[static_cast<size_t>(CawCount++)] = std::move(sample);
					found = true;
					break;
				}
			}
			if (found)
				break;
		}
	}
}

/** @brief A caw from a crow at x, y: quieter the further off, from its side of the screen. */
void SoundCaw(float x, float y)
{
	if (!gbSndInited || !gbSoundOn || HeadlessMode || !Drawable)
		return;
	MakeCaws();
	if (CawCount == 0)
		return;
	const float far = HeroDistance(x, y);
	const float reach = Num("crow_caw_reach", 20.F, 5.F, 40.F);
	if (far > reach)
		return;
	int pick = std::min(static_cast<int>(Roll() * static_cast<float>(CawCount)), CawCount - 1);
	if (pick == LastCaw && CawCount > 1)
		pick = (pick + 1) % CawCount;
	LastCaw = pick;
	SoundSample &caw = *Caws[static_cast<size_t>(pick)];
	if (caw.IsPlaying())
		return;
	const float gain = Num("crow_caw_volume", 0.45F, 0.F, 1.F) * (1 - far / reach) * Between(0.7F, 1.F);
	if (gain <= 0.01F)
		return;
	const Point hero = HeroTile();
	const float across = ((x - static_cast<float>(hero.x)) - (y - static_cast<float>(hero.y))) / 12;
	const int attenuation = std::clamp(static_cast<int>(2000.F * std::log10(gain)), ATTENUATION_MIN, 0);
	const int pan = std::clamp(static_cast<int>(across * 2000), -3000, 3000);
	caw.SetVolume(attenuation + *GetOptions().Audio.soundVolume * (ATTENUATION_MIN / VOLUME_MIN), ATTENUATION_MIN, 0);
	caw.SetStereoPosition(pan);
	caw.Play(1);
}
#else
void SoundCaw(float /*x*/, float /*y*/)
{
}
#endif

/** @brief Whether this crow may caw now; if so the town stays quiet for a while after. */
bool MayCaw(float often)
{
	if (CawQuiet > 0)
		return false;
	const float how = Num("crow_caw", 1.F, 0.F, 4.F) * often;
	if (how <= 0 || Roll() * 4 > how)
		return false;
	CawQuiet = Between(7000, 16000) / std::max(how, 0.25F);
	return true;
}

// --- Choosing where to go -------------------------------------------------------------------------------------

int InAir()
{
	int count = 0;
	for (const Crow &crow : Crows) {
		if (crow.state == State::TakingOff || crow.state == State::Flying || crow.state == State::Landing)
			count++;
	}
	return count;
}

/** @brief A free perch (or open ground) at least `far` tiles from the hero, not too far from where the crow is; -1 none. */
int PickPerch(const Crow &crow, float far)
{
	const Point hero = HeroTile();
	int best = -1;
	float bestScore = -1;
	for (size_t i = 0; i < Perches.size(); i++) {
		const Perch &perch = Perches[i];
		if (perch.taken >= 0)
			continue;
		const float fromHero = HeroDistance(perch.x, perch.y);
		// Somewhere in view or just off it, where it can be seen sitting: not across town.
		if (fromHero < far || fromHero > 18)
			continue;
		const float fromCrow = std::hypot(perch.x - crow.x, perch.y - crow.y);
		const float score = Roll() + (fromCrow < 3 ? -1.F : 0.F) + (perch.lift > 0 ? 0.25F : 0.F);
		if (score > bestScore) {
			bestScore = score;
			best = static_cast<int>(i);
		}
	}
	// Open ground now and then (they feed there), made a perch of its own while it is used.
	const float groundShare = Num("crow_ground", 0.F, 0.F, 1.F);
	if (groundShare > 0 && (best < 0 || Roll() < groundShare)) {
		for (int attempt = 0; attempt < 24; attempt++) {
			const float angle = Roll() * 2 * Pi;
			const float distance = Between(std::max(far, 7.F), 14);
			const Point tile { hero.x + static_cast<int>(std::lround(std::cos(angle) * distance)), hero.y + static_cast<int>(std::lround(std::sin(angle) * distance)) };
			if (!GoodGround(tile, hero))
				continue;
			bool used = false;
			for (const Perch &perch : Perches) {
				if (perch.lift <= 0 && std::abs(perch.x - static_cast<float>(tile.x)) < 1.5F && std::abs(perch.y - static_cast<float>(tile.y)) < 1.5F)
					used = true;
			}
			if (used)
				continue;
			Perches.push_back({ static_cast<float>(tile.x) + Between(-0.3F, 0.3F), static_cast<float>(tile.y) + Between(-0.3F, 0.3F), 0 });
			return static_cast<int>(Perches.size() - 1);
		}
	}
	return best;
}

void FreePerch(Crow &crow)
{
	if (crow.perch >= 0 && static_cast<size_t>(crow.perch) < Perches.size() && Perches[static_cast<size_t>(crow.perch)].taken == static_cast<int>(crow.id))
		Perches[static_cast<size_t>(crow.perch)].taken = -1;
	crow.perch = -1;
}

/** @brief Ground spots nobody uses any more are forgotten. */
void TidyGround()
{
	for (size_t i = Perches.size(); i-- > 0;) {
		if (Perches[i].lift > 0 || Perches[i].taken >= 0)
			continue;
		// Only from the end, so the crows' numbers for theirs stay right.
		if (i + 1 != Perches.size())
			break;
		Perches.pop_back();
	}
}

void SetGoal(Crow &crow, Goal goal)
{
	FreePerch(crow);
	crow.goal = goal;
	const Point hero = HeroTile();
	switch (goal) {
	case Goal::Settle: {
		crow.perch = PickPerch(crow, ScareTiles() + 3);
		if (crow.perch < 0) {
			SetGoal(crow, Goal::Leave);
			return;
		}
		Perch &perch = Perches[static_cast<size_t>(crow.perch)];
		perch.taken = static_cast<int>(crow.id);
		crow.tx = perch.x;
		crow.ty = perch.y;
		crow.tlift = perch.lift;
		crow.left = 60000;
		break;
	}
	case Goal::Wheel: {
		// Over somewhere near, in view: round a spot a few tiles off.
		const float angle = Roll() * 2 * Pi;
		const float distance = Between(3, 8);
		crow.tx = static_cast<float>(hero.x) + std::cos(angle) * distance;
		crow.ty = static_cast<float>(hero.y) + std::sin(angle) * distance;
		crow.tlift = Cruise() * Between(0.9F, 1.3F);
		crow.left = Between(6000, 14000);
		crow.turn = Roll() < 0.5F ? -1.F : 1.F;
		break;
	}
	case Goal::Trail:
		crow.tlift = Cruise() * Between(1.F, 1.25F);
		crow.left = Between(8000, 16000);
		crow.turn = Roll() < 0.5F ? -1.F : 1.F;
		SinceTrail = 0;
		break;
	case Goal::Leave: {
		// Off the way it is heading, give or take, and high: it is out of sight long before it gets there.
		const float angle = crow.heading + Between(-0.8F, 0.8F);
		crow.tx = crow.x + std::cos(angle) * 60;
		crow.ty = crow.y + std::sin(angle) * 60;
		crow.tlift = Cruise() * 1.5F;
		crow.left = 40000;
		break;
	}
	}
}

/** @brief Up into the air (after `delay` milliseconds), for the given goal. */
void Startle(Crow &crow, Goal goal, float delay)
{
	if (crow.state != State::Sitting || crow.startle >= 0)
		return;
	crow.startle = delay;
	crow.next = goal;
}

void BeginTakeOff(Crow &crow)
{
	crow.startle = -1;
	FreePerch(crow);
	crow.state = State::TakingOff;
	crow.fromLift = crow.lift;
	// Away from the hero when it is scared off, else whichever way it faces, give or take.
	const Point hero = HeroTile();
	const float awayX = crow.x - static_cast<float>(hero.x);
	const float awayY = crow.y - static_cast<float>(hero.y);
	if (crow.next == Goal::Leave || HeroDistance(crow.x, crow.y) < ScareTiles() + 1)
		crow.heading = std::atan2(awayY, awayX) + Between(-0.6F, 0.6F);
	else
		crow.heading += Between(-1.2F, 1.2F);
	Play(crow, Anim::TakeOff, Num("crow_takeoff_ms", 650.F, 200.F, 3000.F));
	if (MayCaw(1.5F))
		SoundCaw(crow.x, crow.y);
}

void SitDown(Crow &crow)
{
	crow.state = State::Sitting;
	crow.lift = crow.tlift;
	crow.x = crow.tx;
	crow.y = crow.ty;
	crow.left = Between(15000, 60000);
	crow.fidget = Between(4000, 9000);
	crow.startle = -1;
	Play(crow, Anim::Stand, 1);
}

/** @brief A crow comes back into town: from out of sight, high, to a perch. */
void Return(Crow &crow)
{
	const Point hero = HeroTile();
	const float angle = Roll() * 2 * Pi;
	crow.x = static_cast<float>(hero.x) + std::cos(angle) * OutOfSight;
	crow.y = static_cast<float>(hero.y) + std::sin(angle) * OutOfSight;
	crow.lift = Cruise() * 1.4F;
	crow.heading = angle + Pi + Between(-0.5F, 0.5F);
	crow.state = State::Flying;
	SetGoal(crow, Goal::Settle);
	if (crow.goal != Goal::Settle) {
		// Nowhere to sit: stays away a while longer.
		crow.state = State::Away;
		return;
	}
	Play(crow, Anim::Fly, 1);
	crow.gliding = false;
	crow.beat = Between(1000, 2500);
}

// --- Living ---------------------------------------------------------------------------------------------------

bool HeroBusy()
{
	if (moments::FightOn())
		return true;
	const PLR_MODE mode = MyPlayer->_pmode;
	return mode == PM_ATTACK || mode == PM_RATTACK || mode == PM_SPELL;
}

void Sit(Crow &crow, float ms)
{
	const float hero = HeroDistance(crow.x, crow.y);
	const float scare = ScareTiles() * (crow.lift > 0 ? 0.7F : 1.F);
	// Scared up: the hero coming at a walk, or right by it, or a fight near.
	const bool walking = MyPlayer->isWalking();
	if ((walking && hero < scare) || hero < 2 || (HeroBusy() && hero < scare * 2)) {
		Startle(crow, Goal::Settle, Between(0, 250));
		// The others sitting close by go up with it, one after another.
		for (Crow &other : Crows) {
			if (&other != &crow && other.state == State::Sitting && std::hypot(other.x - crow.x, other.y - crow.y) < 3.5F)
				Startle(other, Goal::Settle, Between(150, 900));
		}
	}
	if (crow.startle >= 0) {
		crow.startle -= ms;
		if (crow.startle <= 0)
			BeginTakeOff(crow);
		return;
	}
	// A played once thing runs to its end before the next.
	if (crow.anim != Anim::Stand) {
		if (crow.animTime < crow.animLength) {
			if (crow.anim == Anim::Hop) {
				const float t = std::clamp(crow.animTime / crow.animLength, 0.F, 1.F);
				crow.x = crow.fromX + (crow.tx - crow.fromX) * t;
				crow.y = crow.fromY + (crow.ty - crow.fromY) * t;
			}
			return;
		}
		if (crow.anim == Anim::Hop) {
			crow.x = crow.tx;
			crow.y = crow.ty;
		}
		Play(crow, Anim::Stand, 1);
	}
	crow.left -= ms;
	if (crow.left <= 0 && InAir() < static_cast<int>(Num("crow_air_max", 4.F, 1.F, 10.F))) {
		// Time to go: somewhere else, a turn in the air, or now and then after the hero.
		const float trail = Num("crow_follow", 0.3F, 0.F, 1.F);
		Goal goal = Roll() < 0.5F ? Goal::Wheel : Goal::Settle;
		if (SinceTrail > 30000 && !HeroBusy() && Roll() < trail)
			goal = Goal::Trail;
		Startle(crow, goal, 0);
		return;
	}
	crow.fidget -= ms;
	if (crow.fidget > 0)
		return;
	// Calm (Curtis 2026-11-30: they twitched like tweakers): long still spells, a small turn now and then.
	crow.fidget = Between(5000, 14000);
	const float pick = Roll();
	if (crow.lift <= 0 && pick < 0.45F) {
		Play(crow, Anim::Peck, Num("crow_peck_ms", 700.F, 200.F, 3000.F));
	} else if (crow.lift <= 0 && pick < 0.7F) {
		// A hop or two along the ground, staying on open ground.
		const float angle = crow.heading + Between(-1.5F, 1.5F);
		const float tx = crow.x + std::cos(angle) * 0.4F;
		const float ty = crow.y + std::sin(angle) * 0.4F;
		if (Open({ static_cast<int>(std::lround(tx)), static_cast<int>(std::lround(ty)) })) {
			crow.heading = angle;
			crow.fromX = crow.x;
			crow.fromY = crow.y;
			crow.tx = tx;
			crow.ty = ty;
			Play(crow, Anim::Hop, Num("crow_hop_ms", 420.F, 150.F, 2000.F));
		}
	} else if (pick < 0.85F) {
		// A look round.
		crow.heading += (Roll() < 0.5F ? -1.F : 1.F) * Between(0.3F, 0.5F);
	} else if (MayCaw(1.F)) {
		Play(crow, Anim::Caw, Num("crow_caw_ms", 900.F, 300.F, 3000.F));
		SoundCaw(crow.x, crow.y);
	}
}

/** @brief Turns the heading toward a point at no more than the crow's own turning speed. */
void Steer(Crow &crow, float tx, float ty, float ms, float turnRate)
{
	const float want = std::atan2(ty - crow.y, tx - crow.x);
	float diff = want - crow.heading;
	while (diff > Pi)
		diff -= 2 * Pi;
	while (diff < -Pi)
		diff += 2 * Pi;
	const float most = turnRate * ms / 1000;
	crow.heading += std::clamp(diff, -most, most);
}

void Climb(Crow &crow, float to, float ms)
{
	const float rate = 45.F * ms / 1000;
	crow.lift += std::clamp(to - crow.lift, -rate, rate);
}

void Fly(Crow &crow, float ms)
{
	const float speed = Speed();
	crow.left -= ms;
	// Wings: beats, then a glide, then beats again; always beats while climbing.
	crow.beat -= ms;
	if (crow.beat <= 0) {
		crow.gliding = !crow.gliding && crow.lift >= crow.tlift - 10;
		crow.beat = crow.gliding ? Between(900, 2600) : Between(700, 1800);
		Play(crow, crow.gliding ? Anim::Glide : Anim::Fly, 1);
	}
	float tx = crow.tx;
	float ty = crow.ty;
	float turnRate = 2.2F;
	switch (crow.goal) {
	case Goal::Settle: {
		const float far = std::hypot(crow.tx - crow.x, crow.ty - crow.y);
		// Near enough to come down on it in a straight glide.
		if (far < 2.2F) {
			crow.state = State::Landing;
			crow.fromX = crow.x;
			crow.fromY = crow.y;
			crow.fromLift = crow.lift;
			crow.heading = std::atan2(crow.ty - crow.y, crow.tx - crow.x);
			Play(crow, Anim::Land, std::max(far / speed * 1000 * 1.4F, Num("crow_land_ms", 650.F, 200.F, 3000.F)));
			return;
		}
		// The hero has come too near its perch on the way: another one.
		if (HeroDistance(crow.tx, crow.ty) < ScareTiles() + 1)
			SetGoal(crow, Goal::Settle);
		// Too long at it: it can't get there (circling round it), so it goes on its way.
		if (crow.left <= 0)
			SetGoal(crow, Goal::Leave);
		// Steeper turns close in, so it doesn't circle its perch for ever.
		turnRate = far < 5 ? 4.F : 2.2F;
		Climb(crow, std::max(crow.tlift + 30, std::min(Cruise(), crow.tlift + far * 25)), ms);
		break;
	}
	case Goal::Wheel:
	case Goal::Trail: {
		float cx = crow.tx;
		float cy = crow.ty;
		if (crow.goal == Goal::Trail) {
			const Point hero = HeroTile();
			cx = static_cast<float>(hero.x);
			cy = static_cast<float>(hero.y);
		}
		// Round the spot: a point ahead of it on the circle.
		const float radius = crow.goal == Goal::Trail ? 2.5F : 3.5F;
		const float angle = std::atan2(crow.y - cy, crow.x - cx) + crow.turn * 0.7F;
		tx = cx + std::cos(angle) * radius;
		ty = cy + std::sin(angle) * radius;
		Climb(crow, crow.tlift, ms);
		if (crow.left <= 0 || (crow.goal == Goal::Trail && HeroBusy()))
			SetGoal(crow, InAir() > static_cast<int>(Num("crow_air_max", 4.F, 1.F, 10.F)) || Roll() < 0.3F ? Goal::Leave : Goal::Settle);
		else if (crow.goal == Goal::Trail && MayCaw(0.6F))
			SoundCaw(crow.x, crow.y);
		break;
	}
	case Goal::Leave:
		Climb(crow, crow.tlift, ms);
		turnRate = 1.2F;
		// Out of sight, even on a wide screen: gone.
		if (HeroDistance(crow.x, crow.y) > OutOfSight || crow.left <= 0) {
			crow.state = State::Away;
			FreePerch(crow);
			return;
		}
		break;
	}
	Steer(crow, tx, ty, ms, turnRate);
	crow.x += std::cos(crow.heading) * speed * ms / 1000;
	crow.y += std::sin(crow.heading) * speed * ms / 1000;
}

void Land(Crow &crow)
{
	// Down along a slope that flattens as it comes in, the last of it a flutter onto its feet.
	const float t = std::clamp(crow.animTime / crow.animLength, 0.F, 1.F);
	const float ease = 1 - (1 - t) * (1 - t);
	crow.x = crow.fromX + (crow.tx - crow.fromX) * ease;
	crow.y = crow.fromY + (crow.ty - crow.fromY) * ease;
	crow.lift = crow.fromLift + (crow.tlift - crow.fromLift) * (1 - (1 - t) * (1 - t) * (1 - t));
	if (t >= 1)
		SitDown(crow);
	// Its perch taken from under it (the hero walked up): round again.
	else if (HeroDistance(crow.tx, crow.ty) < ScareTiles() * 0.8F) {
		crow.state = State::Flying;
		SetGoal(crow, Goal::Settle);
		Play(crow, Anim::Fly, 1);
	}
}

void TakeOff(Crow &crow, float ms)
{
	const float t = std::clamp(crow.animTime / crow.animLength, 0.F, 1.F);
	crow.lift = crow.fromLift + 40 * t * t;
	const float speed = Speed() * t;
	crow.x += std::cos(crow.heading) * speed * ms / 1000;
	crow.y += std::sin(crow.heading) * speed * ms / 1000;
	if (t >= 1) {
		crow.state = State::Flying;
		SetGoal(crow, crow.next);
		Play(crow, Anim::Fly, 1);
		crow.gliding = false;
		crow.beat = Between(1200, 2200);
	}
}

void Populate()
{
	Crows.clear();
	for (Perch &perch : Perches)
		perch.taken = -1;
	const int count = std::clamp(static_cast<int>(std::lround(Num("crow_count", 5.F, 0.F, 12.F) * Strength())), 0, 24);
	const Point hero = HeroTile();
	for (int i = 0; i < count; i++) {
		Crow crow;
		crow.id = static_cast<uint32_t>(i + 1);
		crow.heading = Roll() * 2 * Pi;
		crow.x = static_cast<float>(hero.x);
		crow.y = static_cast<float>(hero.y);
		Crows.push_back(crow);
	}
	// Most of them already sitting about when the hero gets to town; the rest come in later.
	for (Crow &crow : Crows) {
		if (Raining() || Roll() < 0.3F)
			continue;
		crow.perch = PickPerch(crow, 8);
		if (crow.perch < 0)
			continue;
		Perch &perch = Perches[static_cast<size_t>(crow.perch)];
		perch.taken = static_cast<int>(crow.id);
		crow.tx = perch.x;
		crow.ty = perch.y;
		crow.tlift = perch.lift;
		SitDown(crow);
	}
	ReturnIn = Between(8000, 20000);
}

int WantedCount()
{
	return std::clamp(static_cast<int>(std::lround(Num("crow_count", 5.F, 0.F, 12.F) * Strength())), 0, 24);
}

void Live(float ms)
{
	CawQuiet -= ms;
	SinceTrail += ms;
	const bool raining = Raining();
	DryFor = raining ? 0 : DryFor + ms;
	for (Crow &crow : Crows) {
		crow.animTime += ms;
		if (raining && crow.state != State::Away) {
			// Rain: off they go, not all at once.
			if (crow.state == State::Sitting)
				Startle(crow, Goal::Leave, Between(0, 4000));
			else if (crow.state == State::Flying && crow.goal != Goal::Leave)
				SetGoal(crow, Goal::Leave);
			else if (crow.state == State::Landing) {
				crow.state = State::Flying;
				SetGoal(crow, Goal::Leave);
			}
		}
		switch (crow.state) {
		case State::Away: break;
		case State::Sitting: Sit(crow, ms); break;
		case State::TakingOff: TakeOff(crow, ms); break;
		case State::Flying: Fly(crow, ms); break;
		case State::Landing: Land(crow); break;
		}
		// The way it faces: where it is going, or where it looks while it sits.
		crow.way = WayOf(crow.heading);
	}
	TidyGround();
	// One back now and then, once the rain has been gone a while.
	ReturnIn -= ms;
	if (!raining && DryFor > Num("crow_dry_ms", 40000.F, 0.F, 600000.F) && ReturnIn <= 0) {
		ReturnIn = Between(15000, 45000);
		for (Crow &crow : Crows) {
			if (crow.state == State::Away && InAir() < static_cast<int>(Num("crow_air_max", 4.F, 1.F, 10.F))) {
				Return(crow);
				// Now and then a pair.
				if (Roll() > 0.3F)
					break;
			}
		}
	}
}

void MakeFrame()
{
	Frame.clear();
	for (const Crow &crow : Crows) {
		if (crow.state == State::Away)
			continue;
		Sprite sprite;
		sprite.x = crow.x;
		sprite.y = crow.y;
		sprite.lift = crow.lift;
		sprite.way = crow.way;
		sprite.anim = crow.anim;
		sprite.time = crow.animTime;
		sprite.progress = std::clamp(crow.animTime / crow.animLength, 0.F, 1.F);
		// Hops leave the ground a little.
		if (crow.anim == Anim::Hop)
			sprite.lift += 3 * std::sin(sprite.progress * Pi);
		sprite.sky = crow.lift > 2;
		const Point under { static_cast<int>(std::lround(crow.x)), static_cast<int>(std::lround(crow.y)) };
		// A shadow on the ground under it, fainter and softer the higher it is; none on a roof or over a house.
		const bool overGround = InDungeonBounds(under) && IsTileNotSolid(under);
		const bool onPerch = crow.state == State::Sitting && crow.lift > 0;
		sprite.shadow = overGround && !onPerch ? std::clamp(1 - crow.lift / 180, 0.F, 1.F) : 0.F;
		sprite.perched = crow.state == State::Sitting && crow.lift > 2;
		sprite.id = crow.id;
		Frame.push_back(sprite);
	}
}

} // namespace

std::string_view AnimName(Anim anim)
{
	switch (anim) {
	case Anim::Fly: return "fly";
	case Anim::Glide: return "glide";
	case Anim::TakeOff: return "takeoff";
	case Anim::Land: return "land";
	case Anim::Stand: return "stand";
	case Anim::Hop: return "hop";
	case Anim::Peck: return "peck";
	case Anim::Caw: return "caw";
	}
	return "stand";
}

bool Loops(Anim anim)
{
	return anim == Anim::Fly || anim == Anim::Glide || anim == Anim::Stand;
}

bool Any()
{
	return !Frame.empty();
}

size_t Count()
{
	return Frame.size();
}

const Sprite &Get(size_t index)
{
	return Frame[index];
}

void Advance(float ms)
{
	if (MyPlayer == nullptr || MyPlayer->pLvlLoad != 0 || !InTown() || Strength() <= 0) {
		if (!Crows.empty() || Placed)
			Reset();
		return;
	}
	if (!Placed) {
		FindPerches();
		Populate();
	}
	if (static_cast<int>(Crows.size()) != WantedCount())
		Populate();
	if (PauseMode == 0)
		Live(std::min(ms, 100.F));
	MakeFrame();
}

void Reset()
{
	Crows.clear();
	Frame.clear();
	Perches.clear();
	Placed = false;
	DryFor = 1e9F;
	CawQuiet = 0;
	SinceTrail = 1e9F;
}

void SetDrawable(bool drawable)
{
	Drawable = drawable;
}

std::string Text()
{
	std::string text = StrCat("Crows: ", Crows.size(), " in town, ", InAir(), " in the air, ", Perches.size(), " perches; drawable ", Drawable ? "yes" : "no", "\n");
	constexpr std::array<std::string_view, 5> States { "away", "sitting", "taking off", "flying", "landing" };
	for (const Crow &crow : Crows) {
		text += StrCat("  ", crow.id, ": ", States[static_cast<size_t>(crow.state)], " at ", static_cast<int>(crow.x), ",", static_cast<int>(crow.y), " up ", static_cast<int>(crow.lift), " ", AnimName(crow.anim), "\n");
	}
	return text;
}

} // namespace devilution::crows
