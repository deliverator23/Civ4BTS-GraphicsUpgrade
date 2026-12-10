// The terrain's depth as the sun camera sees it (Shadows::DrawSunDepth). The shadow coverage has no depth of its own,
// so a tree standing behind a peak (hidden from the sun by it) would put its shadow on the sunlit peak in front of it.
// With the terrain in this depth buffer, the casters' coverage redraws are depth-tested against it and such trees
// cast nothing. Colour writes are off; only the depth matters.

float4x4 mtxSunWorldViewProj : register(c0);  // sun camera x the terrain draw's world matrix
float4 f4DepthBias : register(c4);            // x = added to depth: the terrain pushed away from the sun a little,
                                              // so casters standing on it (a tree's trunk, a unit's feet) still cast

float4 VSMain(float4 pos : POSITION) : POSITION
{
    float4 p = mul(pos, mtxSunWorldViewProj);
    p.z += f4DepthBias.x * p.w;
    return p;
}

float4 PSMain() : COLOR
{
    return 0;
}
