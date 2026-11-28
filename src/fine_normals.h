// Fine terrain normals ([lighting] TerrainShading=fine): a second normal grid at the terrain's own vertex spacing, for
// the ground around the view.
//
// The main grid (terrain_normals.h) keeps 1 vertex in 4 on a 65-sample map (11.25 world units against the vertices'
// 2.8), so crests come out soft. Taken at the vertices themselves, though, BtS's heights are whole numbers: the ground
// rises in terraces a unit high, and slopes worked out from neighbouring vertices show them as contour lines. They're
// only rounding, so each cell's normal is the slope of a plane fitted to the heights round it by weighted least
// squares (Gaussian weights, sigma 1.2 cells, out to 3; cells not known left out), which averages them out and keeps a
// plane exact, also at the edge of the ground read. On dune pieces that's about three times closer to the shading of
// the true heights than either the main grid or the bare vertices, with no terraces, keeping about 80% of the crests'
// sharpness.
//
// kCells x kCells cells (about 16 plots on a 65-sample map), wrapping: newer terrain overwrites cells of a part of the
// map read earlier. So each cell carries a tag for the copy of the grid it holds (which kCells x kCells block of the
// world: 1 + its x mod 16 + 16 x (its y mod 8), never 0), set with its height and kept in the texture's alpha; a cell
// whose tag isn't the one for where it's read from doesn't count, here or in the shader (which uses the main grid
// there instead).
//
// Pure logic here (no Direct3D), so the test harness can run it; terrain_normals.cpp reads the vertices into it.
#pragma once

#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace FineNormals
{
const int kCells = 1024;
const int kSmoothRadius = 3;  // the plane fit's reach, in cells
const double kSigma = 1.2;    // its Gaussian weights' sigma, in cells
const int kReach = kSmoothRadius;  // a height changed here changes the texels this far round

// Floor division: the block of the world (a copy of the grid) cell c lies in.
inline int Block(int c) { return c >= 0 ? c / kCells : -((-c + kCells - 1) / kCells); }
// The tag of cell (cx, cy): 1..128.
inline uint8_t Tag(int cx, int cy) { return static_cast<uint8_t>(1 + (Block(cx) & 15) + 16 * (Block(cy) & 7)); }

class Grid
{
public:
    void Reset(float spacing)
    {
        m_spacing = spacing;
        m_heights.assign(static_cast<size_t>(kCells) * kCells, std::numeric_limits<float>::quiet_NaN());
        m_tags.assign(static_cast<size_t>(kCells) * kCells, 0);
    }
    bool Ready() const { return m_spacing > 0 && !m_heights.empty(); }
    float Spacing() const { return m_spacing; }
    static size_t Index(int cx, int cy) { return static_cast<size_t>(cy & (kCells - 1)) * kCells + (cx & (kCells - 1)); }
    void Set(int cx, int cy, float h)
    {
        const size_t i = Index(cx, cy);
        m_heights[i] = h;
        m_tags[i] = Tag(cx, cy);
    }
    // Whether the cell holds this part of the map (not unknown, not another part read since).
    bool Holds(int cx, int cy) const
    {
        const size_t i = Index(cx, cy);
        return m_tags[i] == Tag(cx, cy) && !std::isnan(m_heights[i]);
    }
    float At(int cx, int cy) const
    {
        return Holds(cx, cy) ? m_heights[Index(cx, cy)] : std::numeric_limits<float>::quiet_NaN();
    }
    // The cell's normal: the slope of the plane fitted to the heights held round it by weighted least squares (weights
    // a Gaussian of distance, sigma kSigma cells, out to kSmoothRadius; cells not held left out). Terraces average
    // out, a plane comes out exact, also at the edge of the ground read. False if the cell isn't held.
    bool Normal(int cx, int cy, float n[3]) const
    {
        if (!Holds(cx, cy))
            return false;
        static const double* w = Weights();
        const double h0 = m_heights[Index(cx, cy)];
        double s = 0, sx = 0, sy = 0, sxx = 0, syy = 0, sxy = 0, sz = 0, sxz = 0, syz = 0;
        for (int dy = -kSmoothRadius; dy <= kSmoothRadius; ++dy)
            for (int dx = -kSmoothRadius; dx <= kSmoothRadius; ++dx)
            {
                const float h = At(cx + dx, cy + dy);
                if (std::isnan(h))
                    continue;
                const double k = w[dx + kSmoothRadius] * w[dy + kSmoothRadius], z = h - h0;
                s += k, sx += k * dx, sy += k * dy, sxx += k * dx * dx, syy += k * dy * dy, sxy += k * dx * dy;
                sz += k * z, sxz += k * dx * z, syz += k * dy * z;
            }
        // The normal equations for z = a + b dx + c dy, solved for b and c with a eliminated; held cells in a line
        // only (no spread across it) give that direction no slope.
        const double xx = sxx - sx * sx / s, yy = syy - sy * sy / s, xy = sxy - sx * sy / s;
        const double xz = sxz - sx * sz / s, yz = syz - sy * sz / s;
        const double det = xx * yy - xy * xy;
        double b = 0, c = 0;
        if (det > 1e-9 * (std::max)(1.0, xx * yy))
            b = (xz * yy - yz * xy) / det, c = (yz * xx - xz * xy) / det;
        else if (xx > 1e-9)
            b = xz / xx;
        else if (yy > 1e-9)
            c = yz / yy;
        n[0] = static_cast<float>(-b / m_spacing);
        n[1] = static_cast<float>(-c / m_spacing);
        n[2] = 1.0f;
        const float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        for (int k = 0; k < 3; ++k)
            n[k] /= len;
        return true;
    }
    // The texel (A8R8G8B8): rgb = normal x 0.5 + 0.5, a = the tag; 0 where the cell isn't held.
    uint32_t Texel(int cx, int cy) const
    {
        float n[3];
        if (!Normal(cx, cy, n))
            return 0x00808080u;
        uint32_t c[3];
        for (int k = 0; k < 3; ++k)
        {
            const float v = (n[k] * 0.5f + 0.5f) * 255.0f + 0.5f;
            c[k] = static_cast<uint32_t>(v < 0 ? 0 : v > 255 ? 255 : v);
        }
        return (static_cast<uint32_t>(Tag(cx, cy)) << 24) | (c[0] << 16) | (c[1] << 8) | c[2];
    }
    // The texel at texture position (x, y) (0..kCells-1), for whatever part of the map that cell holds now: its tag
    // gives the block (to 16 x 8 blocks, as far as anything here can tell them apart), so its neighbours are read in
    // the same part of the map.
    uint32_t TexelAt(int x, int y) const
    {
        const int tag = m_tags[Index(x, y)];
        if (tag == 0)
            return 0x00808080u;
        const int bx = (tag - 1) & 15, by = (tag - 1) >> 4;
        return Texel((x & (kCells - 1)) + bx * kCells, (y & (kCells - 1)) + by * kCells);
    }

private:
    float m_spacing = 0;
    std::vector<float> m_heights;
    std::vector<uint8_t> m_tags;

    static const double* Weights()
    {
        static double w[2 * kSmoothRadius + 1];
        for (int i = -kSmoothRadius; i <= kSmoothRadius; ++i)
            w[i + kSmoothRadius] = std::exp(-0.5 * i * i / (kSigma * kSigma));
        return w;
    }
};
}  // namespace FineNormals
