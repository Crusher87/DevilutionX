#include "poe2/hd_seams.hpp"

#include <algorithm>
#include <cstdlib>
#include <cmath>
#include <limits>
#include <vector>

namespace devilution {

namespace hd {

int SeamReachOf(float setting)
{
	if (!(setting > 0))
		return 0;
	if (setting <= 1)
		return SeamReach;
	return std::min(static_cast<int>(std::lround(setting)), MostSeamReach);
}

int CutTileArt(uint8_t *pixels, int width, int height, int pitch, const uint8_t *cover, int coverWidth, int scale, int reach)
{
	if (pixels == nullptr || cover == nullptr || width <= 0 || height <= 0 || scale <= 0)
		return 0;
	const size_t total = static_cast<size_t>(width) * height;
	constexpr uint16_t Unreached = std::numeric_limits<uint16_t>::max();
	// How far each pixel is from solid art: 0 is solid art itself; Unreached, a pixel still to fill or left alone.
	std::vector<uint16_t> ring;
	std::vector<size_t> open;
	int filled = 0;
	if (reach > 0)
		ring.assign(total, Unreached);
	for (int y = 0; y < height; y++) {
		uint8_t *row = pixels + static_cast<ptrdiff_t>(y) * pitch;
		const uint8_t *coverRow = cover + static_cast<size_t>(y / scale) * coverWidth;
		for (int x = 0; x < width; x++) {
			uint8_t &alpha = row[x * 4 + 3];
			const uint8_t covered = coverRow[x / scale];
			if (reach <= 0 || covered != 255) {
				alpha = static_cast<uint8_t>(alpha * covered / 255);
				continue;
			}
			if (alpha >= SeamSolidAlpha) {
				if (alpha != 255) {
					alpha = 255;
					filled++;
				}
				ring[static_cast<size_t>(y) * width + x] = 0;
				continue;
			}
			open.push_back(static_cast<size_t>(y) * width + x);
		}
	}
	// Ring by ring outwards from the solid art, each pixel taking the colour of the ones filled before it.
	for (int step = 1; step <= reach && !open.empty(); step++) {
		size_t kept = 0;
		const int before = filled;
		for (const size_t at : open) {
			const int x = static_cast<int>(at % static_cast<size_t>(width));
			const int y = static_cast<int>(at / static_cast<size_t>(width));
			int sum[3] = { 0, 0, 0 };
			int weight = 0;
			for (int dy = -1; dy <= 1; dy++) {
				for (int dx = -1; dx <= 1; dx++) {
					const int nx = x + dx;
					const int ny = y + dy;
					if ((dx == 0 && dy == 0) || nx < 0 || ny < 0 || nx >= width || ny >= height)
						continue;
					if (ring[static_cast<size_t>(ny) * width + nx] >= step)
						continue;
					// The pixels straight beside it count twice the ones across a corner.
					const int share = dx == 0 || dy == 0 ? 2 : 1;
					const uint8_t *from = pixels + static_cast<ptrdiff_t>(ny) * pitch + nx * 4;
					for (int c = 0; c < 3; c++)
						sum[c] += from[c] * share;
					weight += share;
				}
			}
			if (weight == 0) {
				open[kept++] = at;
				continue;
			}
			uint8_t *pixel = pixels + static_cast<ptrdiff_t>(y) * pitch + x * 4;
			const int own = pixel[3];
			for (int c = 0; c < 3; c++) {
				const int spread = (sum[c] + weight / 2) / weight;
				pixel[c] = static_cast<uint8_t>((pixel[c] * own + spread * (255 - own) + 127) / 255);
			}
			pixel[3] = 255;
			// Marked after the ring is done (below), so a ring never reads its own pixels: no smear along the scan.
			ring[at] = static_cast<uint16_t>(step + 1);
			filled++;
		}
		open.resize(kept);
		// Nothing solid anywhere near what is left.
		if (filled == before)
			break;
		for (uint16_t &mark : ring) {
			if (mark == step + 1)
				mark = static_cast<uint16_t>(step);
		}
	}
	return filled;
}

namespace {

/**
 * @brief One way of looking at a picture's slanted edges: along each line (a row or a column), from its outer end
 * inwards to the first solid pixel, the rim's `depth` pixels against the art just inside them.
 */
struct RimLines {
	/** @brief How many lines, and how long each is. */
	int lines;
	int length;
	/** @brief A straight slanted edge moves `shift` pixels along a line every `apart` lines. */
	int apart;
	int shift;
	/** @brief How many lines each way a rim is measured over, so one dark speck doesn't count, every `period` lines:
	 * the game's edge goes in steps, and lines at the same place in a step look alike. */
	int window;
	int period;
	int depth;
	int inner;
};

template <typename PixelAt>
int HealRimLines(const RimLines &look, PixelAt pixel)
{
	// A rim is never made more than this many times brighter.
	constexpr float MostGain = 3.F;
	const auto brightness = [&](int along, int line) {
		const uint8_t *p = pixel(along, line);
		return static_cast<float>(p[0] + p[1] + p[2]) / 3.F;
	};
	const int lines = look.lines;
	const int length = look.length;
	const int depth = look.depth;
	int changed = 0;
	// From one end of each line, then the other: the rim's first pixel each line, and which way is inwards.
	for (const int inward : { 1, -1 }) {
		std::vector<int> rimAt(static_cast<size_t>(lines), -1);
		// Each line's brightness at each depth into the rim, and just inside it.
		std::vector<float> rim(static_cast<size_t>(lines) * depth, 0.F);
		std::vector<float> inside(static_cast<size_t>(lines), 0.F);
		for (int line = 0; line < lines; line++) {
			int a = inward > 0 ? 0 : length - 1;
			while (a >= 0 && a < length && pixel(a, line)[3] != 255)
				a += inward;
			// No art in the line, or it starts at the picture's border: no slanted edge here.
			if (a <= 0 || a >= length - 1)
				continue;
			// How much solid art the line has from its rim in, as far as is looked at.
			int solid = 0;
			while (solid < depth + look.inner && a + inward * solid >= 0 && a + inward * solid < length && pixel(a + inward * solid, line)[3] == 255)
				solid++;
			if (solid < depth + 2)
				continue;
			rimAt[line] = a;
			for (int d = 0; d < depth; d++)
				rim[static_cast<size_t>(line) * depth + d] = brightness(a + inward * d, line);
			for (int d = depth; d < solid; d++)
				inside[line] += brightness(a + inward * d, line) / static_cast<float>(solid - depth);
		}
		// Only a straight slanted edge, the game's own floor edge, counts: where a tuft of grass or the like stands
		// over the floor, its outline is left as it is.
		{
			std::vector<int> straight(static_cast<size_t>(lines), -1);
			const int apart = look.apart;
			for (int line = 0; line < lines; line++) {
				if (rimAt[line] < 0)
					continue;
				int runs = 0;
				for (const int step : { -apart, apart }) {
					const int next = line + step;
					if (next >= 0 && next < lines && rimAt[next] >= 0 && std::abs(rimAt[next] - rimAt[line]) == look.shift)
						runs++;
				}
				const bool through = line >= apart && line + apart < lines && rimAt[line - apart] >= 0 && rimAt[line + apart] >= 0
				    && rimAt[line + apart] - rimAt[line] == rimAt[line] - rimAt[line - apart];
				if (runs == 2 ? through : runs == 1)
					straight[line] = rimAt[line];
			}
			rimAt = std::move(straight);
		}
		// Each depth of the rim on its own is brought to the art inside it, when it is darker or brighter along the edge
		// (the middle of the nearby lines' own rim against inside), not for one dark speck. The dirt's own grain stays,
		// only its brightness changes.
		std::vector<float> gain(static_cast<size_t>(lines) * depth, 1.F);
		std::vector<float> ratios;
		for (int line = 0; line < lines; line++) {
			if (rimAt[line] < 0)
				continue;
			for (int d = 0; d < depth; d++) {
				ratios.clear();
				float rimSum = 0;
				float insideSum = 0;
				for (int step = -look.window; step <= look.window; step += look.period) {
					const int next = line + step;
					if (next < 0 || next >= lines || rimAt[next] < 0 || inside[next] < 1.F)
						continue;
					const float r = rim[static_cast<size_t>(next) * depth + d];
					ratios.push_back(r / inside[next]);
					rimSum += r;
					insideSum += inside[next];
				}
				if (ratios.empty())
					continue;
				std::nth_element(ratios.begin(), ratios.begin() + ratios.size() / 2, ratios.end());
				const float middle = ratios[ratios.size() / 2];
				if (insideSum < 1.F || rimSum < 1.F)
					continue;
				// A rim brighter than the art inside it shows as a line too, a light one: it is brought down the same way.
				if (middle < DarkRimShare || middle > BrightRimShare)
					gain[static_cast<size_t>(line) * depth + d] = std::clamp(insideSum / rimSum, 1.F / MostGain, MostGain);
			}
		}
		for (int line = 0; line < lines; line++) {
			if (rimAt[line] < 0)
				continue;
			for (int d = 0; d < depth; d++) {
				const float g = gain[static_cast<size_t>(line) * depth + d];
				if (g == 1.F)
					continue;
				uint8_t *to = pixel(rimAt[line] + inward * d, line);
				for (int c = 0; c < 3; c++)
					to[c] = static_cast<uint8_t>(std::min(std::lround(to[c] * g), 255L));
				changed++;
			}
		}
	}
	return changed;
}

} // namespace

int HealDarkRims(uint8_t *pixels, int width, int height, int pitch, int scale)
{
	if (pixels == nullptr || width <= 0 || height <= 0 || scale <= 0)
		return 0;
	const auto at = [&](int x, int y) { return pixels + static_cast<ptrdiff_t>(y) * pitch + static_cast<ptrdiff_t>(x) * 4; };
	// Across each row: the rim's first game pixel, and the HD pixel past it (some rims run that much deeper). The game's
	// floor edge moves two game pixels across for each one down.
	int changed = HealRimLines(RimLines { height, width, 2, 2 * scale, 4, scale, scale + 1, 2 * scale },
	    [&](int along, int line) { return at(along, line); });
	// Then down each column: a rim can also be dark where the edge faces up or down, along the top of each step of the
	// edge, which the rows don't see (each row's first pixels below a step are inside the art).
	changed += HealRimLines(RimLines { width, height, 4 * scale, 2 * scale, 4 * scale, 2 * scale, scale, 2 * scale },
	    [&](int along, int line) { return at(line, along); });
	return changed;
}

bool ShapeLightShares(const float *shade, const bool *has, size_t count, float flat, float strength, float &base, float *extra)
{
	// Too little to see: all its ways of facing within this of each other.
	constexpr float LeastSpread = 0.03F;
	constexpr size_t MostWays = 8;
	if (flat < 0.05F || count > MostWays)
		return false;
	float least = std::numeric_limits<float>::max();
	float against[MostWays];
	for (size_t k = 0; k < count; k++) {
		against[k] = std::clamp(1 + (shade[k] / flat - 1) * strength, 0.15F, 2.5F);
		if (has[k])
			least = std::min(least, against[k]);
	}
	if (least == std::numeric_limits<float>::max())
		return false;
	base = least;
	float most = 0;
	for (size_t k = 0; k < count; k++) {
		extra[k] = has[k] ? against[k] - least : 0.F;
		most = std::max(most, extra[k]);
	}
	return most >= LeastSpread;
}

} // namespace hd

} // namespace devilution
