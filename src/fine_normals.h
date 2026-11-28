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

#include <algorithm>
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
        FromSlope(b, c, n);
        return true;
    }
    // The texel (A8R8G8B8): rgb = normal x 0.5 + 0.5, a = the tag; 0 where the cell isn't held.
    uint32_t Texel(int cx, int cy) const
    {
        float n[3];
        if (!Normal(cx, cy, n))
            return 0x00808080u;
        return Pack(n, Tag(cx, cy));
    }
    // TexelAt for every texture position in x0..x1, y0..y1 (inside 0..kCells-1, not wrapping), into rows `pitch`
    // bytes apart: what the upload uses. The same texels, worked out faster: where all 7 x 7 cells round one hold
    // the same part of the map (most of them), the weights are symmetric and complete, so the fit's sums of dx, dy
    // and dx dy are 0, the heights' own level drops out, and the slopes are two separable filters: along x the
    // weights times dx, along y the weights, and the other way round, each over the full weights' sum of dx^2.
    // Elsewhere (the edge of the ground read, cells overwritten by another part of the map, the texture's edge,
    // where the neighbours lie in another block) the full fit, as TexelAt.
    void TexelsAt(int x0, int y0, int x1, int y1, uint32_t* out, size_t pitch) const
    {
        const int r = kSmoothRadius, taps = 2 * r + 1, width = x1 - x0 + 1, kBand = 64;
        static const double* weights = Weights();
        double w[taps], wd[taps], sw = 0, swdd = 0;  // the weights, and times the distance
        for (int k = 0; k < taps; ++k)
            w[k] = weights[k], wd[k] = weights[k] * (k - r), sw += w[k], swdd += w[k] * (k - r) * (k - r);
        const double perFull = 1.0 / (sw * swdd);  // over the fit's sum of k dx^2 (and of k dy^2), every cell held
        // Per row of the band and column: the row's 7 heights times the weights, and times dx; whether its 7 cells
        // share the middle one's tag (and it isn't 0, and they don't cross the texture's edge): 0 if so.
        std::vector<double> across, slopeX, bx(width), cy(width);
        std::vector<uint8_t> rowTag, apart(width);
        const int i0 = (std::max)(x0, r) - x0, i1 = (std::min)(x1, kCells - 1 - r) - x0;  // columns not crossing it
        for (int b0 = y0; b0 <= y1; b0 += kBand)
        {
            const int b1 = (std::min)(y1, b0 + kBand - 1), rows = b1 - b0 + 1 + 2 * r;
            across.assign(static_cast<size_t>(width) * rows, 0.0);
            slopeX.assign(across.size(), 0.0);
            rowTag.assign(across.size(), 1);
            for (int j = 0; j < rows; ++j)
            {
                const int y = b0 - r + j;
                if (y < 0 || y >= kCells)
                    continue;
                const float* h = &m_heights[static_cast<size_t>(y) * kCells];
                const uint8_t* t = &m_tags[static_cast<size_t>(y) * kCells];
                double* s = &across[static_cast<size_t>(j) * width];
                double* d = &slopeX[static_cast<size_t>(j) * width];
                uint8_t* a = &rowTag[static_cast<size_t>(j) * width];
                for (int i = i0; i <= i1; ++i)
                {
                    const int x = x0 + i - r;  // the row's first cell
                    int diff = t[x + r] == 0;
                    double ss = 0, dd = 0;
                    for (int k = 0; k < taps; ++k)
                    {
                        diff |= t[x + k] ^ t[x + r];
                        ss += w[k] * h[x + k];
                        dd += wd[k] * h[x + k];
                    }
                    s[i] = ss, d[i] = dd, a[i] = diff != 0;
                }
            }
            for (int y = b0; y <= b1; ++y)
            {
                // down: the rows' sums times the weights (x slope), and times dy (y slope); apart unless all 7 rows'
                // cells share the middle cell's tag (rows past the texture's edge stay apart)
                std::fill(bx.begin(), bx.end(), 0.0);
                std::fill(cy.begin(), cy.end(), 0.0);
                const uint8_t* t = &m_tags[static_cast<size_t>(y) * kCells + x0];
                for (int i = 0; i < width; ++i)
                    apart[i] = y < r || y >= kCells - r;
                for (int k = 0; k < taps; ++k)
                {
                    const size_t q = static_cast<size_t>(y - b0 + k) * width;
                    const double *s = &across[q], *d = &slopeX[q];
                    const uint8_t* a = &rowTag[q];
                    const uint8_t* tk = &m_tags[static_cast<size_t>((std::max)(0, (std::min)(kCells - 1, y - r + k))) * kCells + x0];
                    for (int i = 0; i < width; ++i)
                    {
                        apart[i] |= a[i] | (tk[i] != t[i]);
                        bx[i] += w[k] * d[i];
                        cy[i] += wd[k] * s[i];
                    }
                }
                uint32_t* row = reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(out) + (y - y0) * pitch);
                for (int i = 0; i < width; ++i)
                {
                    const double b = bx[i] * perFull, c = cy[i] * perFull;
                    if (!apart[i] && std::isfinite(b) && std::isfinite(c))  // (a held cell of unknown height: full fit)
                    {
                        float n[3];
                        FromSlope(b, c, n);
                        row[i] = Pack(n, t[i]);
                    }
                    else
                        row[i] = TexelAt(x0 + i, y);
                }
            }
        }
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

    // The unit normal of the slope b (height per cell along x), c (along y).
    void FromSlope(double b, double c, float n[3]) const
    {
        n[0] = static_cast<float>(-b / m_spacing);
        n[1] = static_cast<float>(-c / m_spacing);
        n[2] = 1.0f;
        const float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        for (int k = 0; k < 3; ++k)
            n[k] /= len;
    }
    static uint32_t Pack(const float n[3], uint8_t tag)
    {
        uint32_t c[3];
        for (int k = 0; k < 3; ++k)
        {
            const float v = (n[k] * 0.5f + 0.5f) * 255.0f + 0.5f;
            c[k] = static_cast<uint32_t>(v < 0 ? 0 : v > 255 ? 255 : v);
        }
        return (static_cast<uint32_t>(tag) << 24) | (c[0] << 16) | (c[1] << 8) | c[2];
    }
    static const double* Weights()
    {
        static double w[2 * kSmoothRadius + 1];
        for (int i = -kSmoothRadius; i <= kSmoothRadius; ++i)
            w[i + kSmoothRadius] = std::exp(-0.5 * i * i / (kSigma * kSigma));
        return w;
    }
};
}  // namespace FineNormals
