#include "poe2/hd_seams.hpp"

#include <algorithm>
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

int HealDarkRims(uint8_t *pixels, int width, int height, int pitch, int scale)
{
	if (pixels == nullptr || width <= 0 || height <= 0 || scale <= 0)
		return 0;
	const int depth = scale;
	const int inner = 2 * scale;
	const auto pixel = [&](int x, int y) { return pixels + static_cast<ptrdiff_t>(y) * pitch + static_cast<ptrdiff_t>(x) * 4; };
	const auto brightness = [&](int x, int y) {
		const uint8_t *p = pixel(x, y);
		return static_cast<float>(p[0] + p[1] + p[2]) / 3.F;
	};
	int changed = 0;
	// Left edges, then right edges: the rim's first pixel each row, and which way is inwards.
	for (const int inward : { 1, -1 }) {
		std::vector<int> rimAt(static_cast<size_t>(height), -1);
		std::vector<float> rim(static_cast<size_t>(height), 0.F);
		std::vector<float> inside(static_cast<size_t>(height), 0.F);
		std::vector<int> reachOf(static_cast<size_t>(height), 0);
		for (int y = 0; y < height; y++) {
			int x = inward > 0 ? 0 : width - 1;
			while (x >= 0 && x < width && pixel(x, y)[3] != 255)
				x += inward;
			// No art in the row, or it starts at the picture's border: no slanted edge here.
			if (x < 0 || x >= width || x == 0 || x == width - 1)
				continue;
			// How much solid art the row has from its rim in, as far as is looked at.
			int solid = 0;
			while (solid < 2 * depth + 1 + inner && x + inward * solid >= 0 && x + inward * solid < width && pixel(x + inward * solid, y)[3] == 255)
				solid++;
			if (solid < 2 * depth + 2)
				continue;
			rimAt[y] = x;
			reachOf[y] = solid;
			for (int d = 0; d < depth; d++)
				rim[y] += brightness(x + inward * d, y) / static_cast<float>(depth);
			// Inside starts a pixel past the rim: some rims run a pixel deeper than a game pixel.
			for (int d = depth + 1; d < std::min(depth + 1 + inner, solid); d++)
				inside[y] += brightness(x + inward * d, y) / static_cast<float>(std::min(depth + 1 + inner, solid) - depth - 1);
		}
		for (int y = 0; y < height; y++) {
			if (rimAt[y] < 0)
				continue;
			float rimSum = 0;
			float insideSum = 0;
			for (int dy = -4; dy <= 4; dy++) {
				const int ny = y + dy;
				if (ny < 0 || ny >= height || rimAt[ny] < 0)
					continue;
				rimSum += rim[ny];
				insideSum += inside[ny];
			}
			if (insideSum < 1.F || rimSum >= DarkRimShare * insideSum)
				continue;
			// The rim takes the colours two game pixels in, and the pixel past it too where it is still as dark.
			for (int d = 0; d <= depth; d++) {
				uint8_t *to = pixel(rimAt[y] + inward * d, y);
				const uint8_t *from = pixel(rimAt[y] + inward * std::min(d + 2 * depth, reachOf[y] - 1), y);
				if (d == depth && brightness(rimAt[y] + inward * d, y) >= DarkRimShare * (from[0] + from[1] + from[2]) / 3.F)
					continue;
				to[0] = from[0];
				to[1] = from[1];
				to[2] = from[2];
				changed++;
			}
		}
	}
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
