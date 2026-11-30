/**
 * @file poe2/crows.hpp
 *
 * Crows over Tristram (Curtis 2026-11-29): a few crows live in town. They sit on the roof tops, the graves and the
 * fences, peck about on open ground, caw now and then, take off and wheel about, sometimes trail the hero for a while,
 * scatter when the hero comes running or a fight starts, and fly off when it rains, coming back once it has stopped.
 * Never more than a few are in the air at once.
 *
 * This file knows where they are and what they do; hd.cpp draws them in the HD light from their pictures (16 ways of
 * facing, one sheet for each thing they do; see CrowArt below). Looks and sound only: nothing here touches the game
 * state, saves or the game's seeded random numbers, and nothing can be hit or clicked.
 *
 * The console's feel("crows", 0) sends them away, 1 is normal, 2 lets twice as many live in town.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace devilution::crows {

/** @brief The ways a crow faces on screen: 0 down the screen, then round as the screen is seen (4 left, 8 up, 12 right). */
inline constexpr int Ways = 16;

/** @brief What a crow is doing, each its own sheet of pictures. */
enum class Anim : uint8_t {
	/** Wings beating, a loop. */
	Fly,
	/** Wings held out, a loop (a still picture will do). */
	Glide,
	/** From standing to flying, played once. */
	TakeOff,
	/** From flying to standing, played once. */
	Land,
	/** Standing, a slow loop (a still picture will do). */
	Stand,
	/** A hop along the ground, played once. */
	Hop,
	/** Head down to the ground and up again, played once. */
	Peck,
	/** A caw: head up, beak open, played once. */
	Caw,
};
inline constexpr size_t NumAnims = 8;

/** @brief The sheet's name for each (crow_<name>.png). */
std::string_view AnimName(Anim anim);
/** @brief Whether it loops (else it is played once, over the time the crow takes for it). */
bool Loops(Anim anim);

/**
 * How the crow's pictures are laid out, for the art made for it (one PNG a thing it does, in the HD folder at
 * props\crow\crow_<name>.png, with an optional shape map beside it, crow_<name>_n.png, as the rat's run has):
 * - A cell is CellPixels square (twice the game's size): one column a frame, as many frames as the loop has; one row a
 *   way of facing, Ways rows, in the order above (row 0 facing down the screen, row 4 left, row 8 up, row 12 right).
 * - The crow's root (between its feet when it stands; the middle of its body, where the feet hang from, when it flies)
 *   is at AnchorX, AnchorY in every cell, in game pixels.
 * - Seen from the game's own camera: from the front-ish and above, as the heroes are drawn.
 */
namespace art {
inline constexpr int CellPixels = 128;
inline constexpr float AnchorX = 32;
inline constexpr float AnchorY = 44;
} // namespace art

/** @brief One crow as it stands or flies this frame. */
struct Sprite {
	/** @brief The point on the ground under it, in tiles. */
	float x = 0;
	float y = 0;
	/** @brief How high above that ground it is, in game pixels. */
	float lift = 0;
	int way = 0;
	Anim anim = Anim::Stand;
	/** @brief For a loop, how long it has been at it, in milliseconds; played once, how far through, 0 to 1. */
	float time = 0;
	float progress = 0;
	/** @brief How much of it shows, 0 to 1 (it comes and goes only out of sight; this is for the switch). */
	float alpha = 1;
	/** @brief Drawn over the whole world: it is in the air or on a roof, over whatever stands below it. */
	bool sky = false;
	/** @brief How dark its shadow on the ground under it is, 0 (none: high up, or over a roof) to 1. */
	float shadow = 0;
	/** @brief Sitting up on a roof, a stone or a branch: a small dark touch under its feet there, so it sits on it. */
	bool perched = false;
	/** @brief Its own number, for its own small differences (size, colour). */
	uint32_t id = 0;
};

/** @brief Whether any crow is to be drawn this frame. */
bool Any();
/** @brief The crows to be drawn this frame. */
size_t Count();
const Sprite &Get(size_t index);

/** @brief Once a drawn frame: they live. */
void Advance(float ms);
/** @brief Forgets the town (a new game, a level change). */
void Reset();
/** @brief hd.cpp says whether it has pictures to draw them with; without any they keep quiet too. */
void SetDrawable(bool drawable);

/** @brief For the console: where they are and what they're doing. */
std::string Text();

} // namespace devilution::crows
