// Hill shadows' block tops: the highest height round each kBlock x kBlock block of cells of the height texture, so
// the hill shadow pass (hill_shadow.hlsl) can stop its beams above the highest ground any of them can still reach
// from the area in view, rather than above the highest anywhere on the map. That doesn't change the mask: a step only
// adds shade where the ground rises above the beam, and past that height none can. (Skipping the height reads in
// blocks below the beam, the tops on the card, changed nothing either but was slower: a step costs about the same
// with or without its read.)
//
// A block's top covers kReach cells beyond it on every side: a bilinear sample reads the cell at or below its position
// and the next one, with a cell to spare for rounding.
//
// Pure logic here (no Direct3D), so the test harness can run it; terrain_normals.cpp keeps it and uploads it.
#pragma once

#include <algorithm>
#include <vector>

#include "terrain_cells.h"

namespace HillTops
{
const int kBlock = 8;
const int kReach = 2;

// Floor division.
inline int FloorDiv(int a, int b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }

class Tops
{
public:
    void Reset(int cells)
    {
        m_cells = cells;
        m_blocks = cells / kBlock;
        m_tops.assign(static_cast<size_t>(m_blocks) * m_blocks, -1e30f);
    }
    bool Ready() const { return m_blocks > 0; }
    int Blocks() const { return m_blocks; }
    float Top(int bx, int by) const { return m_tops[Index(bx, by)]; }

    // Heights changed in cells r (grid coordinates; past the grid's edge wraps): the tops of the blocks they reach
    // worked out again from at(x, y), the texture's height at cell (x, y), 0..cells-1. Returns those blocks (block
    // coordinates, wrapping as the cells do; at most the whole grid of blocks).
    template <class At>
    TerrainCells::Rect Update(const TerrainCells::Rect& r, At at)
    {
        TerrainCells::Rect blocks;
        if (r.Empty() || !Ready())
            return blocks;
        blocks.x0 = FloorDiv(r.x0 - kReach, kBlock), blocks.x1 = FloorDiv(r.x1 + kReach, kBlock);
        blocks.y0 = FloorDiv(r.y0 - kReach, kBlock), blocks.y1 = FloorDiv(r.y1 + kReach, kBlock);
        blocks = TerrainCells::ClampToGrid(blocks, m_blocks);
        const int mask = m_cells - 1;
        for (int by = blocks.y0; by <= blocks.y1; ++by)
            for (int bx = blocks.x0; bx <= blocks.x1; ++bx)
            {
                float top = -1e30f;
                for (int cy = by * kBlock - kReach; cy < (by + 1) * kBlock + kReach; ++cy)
                    for (int cx = bx * kBlock - kReach; cx < (bx + 1) * kBlock + kReach; ++cx)
                        top = (std::max)(top, at(cx & mask, cy & mask));
                m_tops[Index(bx, by)] = top;
            }
        return blocks;
    }

    // The highest top of the blocks of cells x0..x1, y0..y1 (wrapping): no sample whose position's cell (rounded
    // down) lies there reads a height above it.
    float Highest(int x0, int y0, int x1, int y1) const
    {
        TerrainCells::Rect b;
        b.Add(FloorDiv(x0, kBlock), FloorDiv(y0, kBlock), FloorDiv(x1, kBlock), FloorDiv(y1, kBlock));
        b = TerrainCells::ClampToGrid(b, m_blocks);
        float top = -1e30f;
        for (int by = b.y0; by <= b.y1; ++by)
            for (int bx = b.x0; bx <= b.x1; ++bx)
                top = (std::max)(top, m_tops[Index(bx, by)]);
        return top;
    }

private:
    size_t Index(int bx, int by) const
    {
        return static_cast<size_t>(by & (m_blocks - 1)) * m_blocks + (bx & (m_blocks - 1));
    }
    int m_cells = 0, m_blocks = 0;
    std::vector<float> m_tops;
};
}  // namespace HillTops
