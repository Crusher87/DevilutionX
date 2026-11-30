#include "poe2/crow_standin.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

#include "poe2/atmosphere.hpp"

namespace devilution::crows::standin {

namespace {

constexpr float Pi = 3.14159265F;
/** @brief Sheet pixels to a game pixel. */
constexpr float Fine = static_cast<float>(art::CellPixels) / 64;

struct Pt {
	float x;
	float y;
};

struct Cell {
	std::vector<uint8_t> &rgba;
	int sheetWidth;
	int left;
	int top;

	void over(int px, int py, const std::array<float, 3> &colour, float cover)
	{
		if (cover <= 0 || px < 0 || py < 0 || px >= art::CellPixels || py >= art::CellPixels)
			return;
		uint8_t *at = &rgba[(static_cast<size_t>(top + py) * sheetWidth + left + px) * 4];
		const float under = static_cast<float>(at[3]) / 255 * (1 - cover);
		const float all = cover + under;
		for (int c = 0; c < 3; c++)
			at[c] = static_cast<uint8_t>(std::clamp((colour[c] * cover + static_cast<float>(at[c]) * under) / all, 0.F, 255.F));
		at[3] = static_cast<uint8_t>(std::clamp(all * 255 + 0.5F, 0.F, 255.F));
	}
};

/** @brief How the crow is turned on screen and where its root is. */
struct View {
	float cosine;
	float sine;
	/** @brief A point on the bird (forward, to its right, up; game pixels) on the cell, in its pixels. */
	Pt at(float forward, float side, float up) const
	{
		const float gx = forward * cosine - side * sine;
		const float gy = forward * sine + side * cosine;
		return { (art::AnchorX + gx) * Fine, (art::AnchorY + gy * 0.5F - up) * Fine };
	}
};

bool Inside(const std::vector<Pt> &poly, float x, float y)
{
	bool in = false;
	for (size_t i = 0, j = poly.size() - 1; i < poly.size(); j = i++) {
		if ((poly[i].y > y) != (poly[j].y > y) && x < (poly[j].x - poly[i].x) * (y - poly[i].y) / (poly[j].y - poly[i].y) + poly[i].x)
			in = !in;
	}
	return in;
}

/** @brief Fills a shape by sampling each pixel four times; `inside` takes a point in the cell's pixels. */
template <typename InsideFn>
void Fill(Cell &cell, float x0, float y0, float x1, float y1, const std::array<float, 3> &colour, InsideFn inside)
{
	for (int py = std::max(static_cast<int>(y0) - 1, 0); py <= std::min(static_cast<int>(y1) + 1, art::CellPixels - 1); py++) {
		for (int px = std::max(static_cast<int>(x0) - 1, 0); px <= std::min(static_cast<int>(x1) + 1, art::CellPixels - 1); px++) {
			int hits = 0;
			for (const auto &[sx, sy] : { std::pair { 0.25F, 0.25F }, std::pair { 0.75F, 0.25F }, std::pair { 0.25F, 0.75F }, std::pair { 0.75F, 0.75F } }) {
				if (inside(static_cast<float>(px) + sx, static_cast<float>(py) + sy))
					hits++;
			}
			cell.over(px, py, colour, static_cast<float>(hits) / 4);
		}
	}
}

void Polygon(Cell &cell, const std::vector<Pt> &poly, const std::array<float, 3> &colour)
{
	float x0 = 1e9F, y0 = 1e9F, x1 = -1e9F, y1 = -1e9F;
	for (const Pt &p : poly) {
		x0 = std::min(x0, p.x);
		y0 = std::min(y0, p.y);
		x1 = std::max(x1, p.x);
		y1 = std::max(y1, p.y);
	}
	Fill(cell, x0, y0, x1, y1, colour, [&](float x, float y) { return Inside(poly, x, y); });
}

/** @brief A thick line, `ra` wide at a and `rb` at b (half widths, game pixels). */
void Capsule(Cell &cell, Pt a, float ra, Pt b, float rb, const std::array<float, 3> &colour)
{
	ra *= Fine;
	rb *= Fine;
	const float r = std::max(ra, rb);
	Fill(cell, std::min(a.x, b.x) - r, std::min(a.y, b.y) - r, std::max(a.x, b.x) + r, std::max(a.y, b.y) + r, colour, [&](float x, float y) {
		const float dx = b.x - a.x;
		const float dy = b.y - a.y;
		const float length = dx * dx + dy * dy;
		const float t = length > 0 ? std::clamp(((x - a.x) * dx + (y - a.y) * dy) / length, 0.F, 1.F) : 0.F;
		const float qx = x - (a.x + dx * t);
		const float qy = y - (a.y + dy * t);
		return std::sqrt(qx * qx + qy * qy) <= ra + (rb - ra) * t;
	});
}

constexpr std::array<float, 3> Body { 62, 58, 72 };
constexpr std::array<float, 3> Wing { 78, 74, 90 };
constexpr std::array<float, 3> Beak { 105, 95, 90 };

/** @brief The crow in the air: wings out at `flap` (radians, up positive), legs tucked or `legs` hanging. */
void PaintFlying(Cell &cell, const View &view, float flap, bool legs)
{
	const float span = 19;
	const float c = std::cos(flap);
	const float s = std::sin(flap);
	for (const float side : { -1.F, 1.F }) {
		const std::vector<Pt> wing {
			view.at(3, side * 2, 0),
			view.at(-1, side * span * 0.55F * c, span * 0.55F * s + 1),
			view.at(-3, side * span * c, span * s),
			view.at(-7, side * span * 0.8F * c, span * 0.8F * s),
			view.at(-5, side * 2, 0),
		};
		Polygon(cell, wing, Wing);
	}
	if (legs) {
		Capsule(cell, view.at(-2, -1, -1), 0.5F, view.at(-3, -1, -6), 0.4F, Beak);
		Capsule(cell, view.at(-2, 1, -1), 0.5F, view.at(-3, 1, -6), 0.4F, Beak);
	}
	// Tail, body, head and beak.
	Polygon(cell, { view.at(-6, -1.5F, 0), view.at(-13, -3.5F, 0), view.at(-13, 3.5F, 0), view.at(-6, 1.5F, 0) }, Body);
	Capsule(cell, view.at(-6, 0, 0), 2.4F, view.at(4, 0, 0.5F), 3.F, Body);
	Capsule(cell, view.at(6, 0, 1), 2.2F, view.at(7, 0, 1), 2.2F, Body);
	Capsule(cell, view.at(8.5F, 0, 1), 0.9F, view.at(11.5F, 0, 0.6F), 0.3F, Beak);
}

/**
 * @brief The crow on its feet: `bob` lifts all of it, `head` lowers the head toward the ground (0 up, 1 at the ground),
 * `gape` opens the beak, `wings` lifts them a little off the back.
 */
void PaintStanding(Cell &cell, const View &view, float bob, float head, float gape, float wings, float headUp = 0)
{
	const float up = bob;
	Capsule(cell, view.at(0, -1.2F, up + 0), 0.5F, view.at(0.5F, -1.2F, up + 6), 0.6F, Beak);
	Capsule(cell, view.at(0, 1.2F, up + 0), 0.5F, view.at(0.5F, 1.2F, up + 6), 0.6F, Beak);
	// Tail down behind, body leaning forward.
	Capsule(cell, view.at(-6, 0, up + 9), 1.8F, view.at(-11, 0, up + 4), 1.F, Body);
	Capsule(cell, view.at(-5, 0, up + 9), 3.4F, view.at(3, 0, up + 11), 3.6F, Body);
	if (wings > 0) {
		for (const float side : { -1.F, 1.F })
			Polygon(cell, { view.at(2, side * 3, up + 12), view.at(-3, side * (3 + 6 * wings), up + 12 + 5 * wings), view.at(-7, side * 3, up + 10) }, Wing);
	}
	const float hx = 5.5F + 2.5F * head;
	const float hz = 14 - 10 * head + 2 * headUp;
	Capsule(cell, view.at(3, 0, up + 12), 2.6F, view.at(hx, 0, up + hz), 2.4F, Body);
	const float bx = hx + 2.8F;
	Capsule(cell, view.at(bx - 1, 0, up + hz + gape * 0.6F), 0.8F, view.at(bx + 2.5F, 0, up + hz - 0.8F + gape * 1.4F + headUp * 0.6F), 0.3F, Beak);
	if (gape > 0)
		Capsule(cell, view.at(bx - 1, 0, up + hz - gape * 0.6F), 0.7F, view.at(bx + 2, 0, up + hz - 1.4F - gape * 1.2F + headUp * 0.4F), 0.3F, Beak);
}

int FramesOf(Anim anim)
{
	switch (anim) {
	case Anim::Fly: return 8;
	case Anim::Glide: return 1;
	case Anim::TakeOff: return 6;
	case Anim::Land: return 6;
	case Anim::Stand: return 1;
	case Anim::Hop: return 4;
	case Anim::Peck: return 6;
	case Anim::Caw: return 6;
	}
	return 1;
}

void Paint(Cell &cell, Anim anim, int frame, int frames, const View &view)
{
	const float t = frames > 1 ? static_cast<float>(frame) / static_cast<float>(frames - 1) : 0.F;
	const float loop = static_cast<float>(frame) / static_cast<float>(frames);
	switch (anim) {
	case Anim::Fly:
		PaintFlying(cell, view, 0.75F * std::sin(loop * 2 * Pi), false);
		break;
	case Anim::Glide:
		PaintFlying(cell, view, 0.12F, false);
		break;
	case Anim::TakeOff:
	case Anim::Land: {
		// The first (take off) or last (land) frame stands; the rest beat hard with legs down.
		const float along = anim == Anim::TakeOff ? t : 1 - t;
		if (along < 0.15F)
			PaintStanding(cell, view, 0, 0, 0, 1);
		else
			PaintFlying(cell, view, 0.95F * std::sin(along * 3 * Pi), true);
		break;
	}
	case Anim::Stand:
		PaintStanding(cell, view, 0, 0, 0, 0);
		break;
	case Anim::Hop:
		PaintStanding(cell, view, 3 * std::sin(t * Pi), 0, 0, 0.6F * std::sin(t * Pi));
		break;
	case Anim::Peck:
		PaintStanding(cell, view, 0, std::sin(t * Pi), 0, 0);
		break;
	case Anim::Caw: {
		const float open = std::sin(t * Pi);
		PaintStanding(cell, view, 0, 0, open, 0.3F * open, open);
		break;
	}
	}
}

} // namespace

bool Sheet(Anim anim, int &frames, std::vector<uint8_t> &rgba)
{
	if (atmosphere::Value("crow_standin", 0.F) < 1)
		return false;
	frames = FramesOf(anim);
	const int width = frames * art::CellPixels;
	rgba.assign(static_cast<size_t>(width) * art::CellPixels * Ways * 4, 0);
	for (int way = 0; way < Ways; way++) {
		// Way 0 faces down the screen, then round as the screen is seen; the ground plane is squashed to half on it.
		const float screen = (90 + 360.F / Ways * static_cast<float>(way)) * Pi / 180;
		const float heading = std::atan2(2 * std::sin(screen), std::cos(screen));
		const View view { std::cos(heading), std::sin(heading) };
		for (int frame = 0; frame < frames; frame++) {
			Cell cell { rgba, width, frame * art::CellPixels, way * art::CellPixels };
			Paint(cell, anim, frame, frames, view);
		}
	}
	return true;
}

} // namespace devilution::crows::standin
