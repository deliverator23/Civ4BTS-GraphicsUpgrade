// BtS terrain with sun shadows and re-lighting.
//
// Draws a BtS terrain layer exactly as BtS's own Terrain_SplatTile "TerrainShader" does (same inputs, same constant
// registers, same output), and darkens it by the sun-shadow texture built from the previous frame's casters. Because
// the registers match BtS's, the game's constants are used as they are; only mtxShadow (c20-c23), f4Shadow (PS c10)
// and the textures on s4-s6 are added.
//
// BtS's shading (from its compiled shader): colour = (base + detail + lightmap - 1) * fog of war, alpha = base alpha.
// With the lighting on (c15.x = 1), the lightmap is re-lit with the INI colours first. BtS bakes it at half strength,
// texel = (ambient + sun x amount) / 2, so amount = (2 x texel - baked ambient) / baked sun (averaged over the
// channels), and the texel becomes (ambient' + sun' x amount) / 2.
// Per pixel, when the sun's direction differs from the one BtS baked with: amount += N . L' - N . L_baked, with N from
// the terrain normal map (s5; built from the terrain's own vertex buffers). At BtS's direction that adds
// nothing, so the terrain stays exactly as baked; as the sun moves, the hill shading follows it.
// [lighting] TerrainShading (c22): the lightmap is coarse (about 18 world units a texel against the mesh's 2.8), so at a
// sharp crest a texel averages the lit face with the one behind it, and the correction above can't take that out.
// normals (x = 1): amount = N . L' where the normal is known, the lightmap left out. mesh (Shader Model 3, y > 0): N is
// also turned towards each triangle's own slope (the world position's screen derivatives), at the mesh's spacing,
// where it differs by more than BtS's whole-number heights can put it out. fine (Shader Model 3, c32 and s8): N from a
// second normal map at the vertices' spacing, each normal a plane fitted through the terraces, where it holds the ground.
// Detail normals ([terrain] DetailNormals): the ground's small bumps, tiled like the detail texture. They tilt that
// normal, and amount += N_detail . L' - N . L': the bumps are lit by the sun as it is now. They come from a normal
// map shipped with the detail texture (s7, tangent space: red along +u, green along -v), or else from the detail
// texture's own brightness, read as height (two more samples, one texel along u and v).
// Built a second time with SM3 (Shader Model 3), for every terrain draw the card allows: the blend sheet
// (BtS's base texture: 4 tiles across, the engine's texture coordinates running to half a texel inside the square's
// tile) read inside its tile at every mip (c23): the coordinates clamped a texel of the next coarser mip in from the
// tile's edges, read with the unclamped coordinates' derivatives, so filtering never takes colour or alpha from the
// neighbouring tile in the sheet (thin lines along square edges otherwise, where neighbouring tiles differ). The tile
// and the clamped position come from the coordinates at the centroid (the part of the pixel the triangle covers): with
// multisampling, a pixel on a square's edge is shaded at its centre for each square's triangle, and the centre can lie
// just outside a triangle, so its coordinates run on into the next tile in the sheet (a faint line of that tile's colour
// and alpha along the square's edge). The derivatives still come from the centre's.

float4x4 mtxWorldViewProj : register(c0);
float4x3 mtxWorld : register(c4);
float4x2 mtxFOW : register(c7);
float4x2 mtxLightmap : register(c9);
float fDetailTexScaling : register(c11);
float4x4 mtxShadow : register(c20);  // world -> shadow texture (projective)

sampler2D TerrainBase : register(s0);
sampler2D TerrainFOWar : register(s1);
sampler2D TerrainLightmap : register(s2);
sampler2D TerrainDetail : register(s3);
sampler2D ShadowMap : register(s4);  // .r = light factor from objects' shadows (1 = lit), shadow_blur.hlsl
float4 f4Shadow : register(c10);     // x = darkness for hill shadows, z = 1: objects' shadows on (s4 bound),
                                     // w = [lighting] TerrainLeastLight (0 = off)
float4 f4BakedAmbient : register(c11);
float4 f4BakedSunInv : register(c12);  // 1 / baked sun colour
float4 f4Ambient : register(c13);
float4 f4Sun : register(c14);
float4 f4Relight : register(c15);      // x = 1: re-light the lightmap with c13/c14
float4 f4LightNew : register(c16);     // xyz: towards the INI sun (unit)
float4 f4LightBaked : register(c17);   // xyz: towards the sun BtS baked with (unit)
float4 f4NormalMap : register(c18);    // x = 1 / (spacing x cells), y = 0.5 / cells, z = 1: use the normal map,
                                       // w = 1: hill shadows (s6)
float4 f4HillGrid : register(c19);     // world xy -> hill mask uv: x = scale, yz = offset
sampler2D TerrainNormals : register(s5);  // rgb = normal x 0.5 + 0.5, a = 1 where known
sampler2D HillShadows : register(s6);     // a = shaded by hills (0..1)
float4 f4DetailAxes : register(c20);      // xy: world direction of +u in the detail texture, zw: of +v (unit)
float4 f4DetailNormal : register(c21);    // x = strength of s7's normal map, y = strength of the normals made from
                                          // the detail texture (0 = none), zw = one detail texel in uv
sampler2D DetailNormals : register(s7);   // a normal map for the detail texture, or nothing (f4DetailNormal.x = 0)
float4 f4Shading : register(c22);         // x = 1: shade from the normals, not the lightmap; y = how far the normal turns
                                          // to the mesh's own slope (Shader Model 3 only)
#ifdef SM3
// TerrainShading fine (fine_normals.h): normals at the vertices' spacing, fitted planes, kCells (1024) square,
// wrapping; a = the tag of the part of the map a texel holds (1 + block x mod 16 + 16 x (block y mod 8)).
sampler2D FineNormals : register(s8);
float4 f4Fine : register(c32);            // x = 1 / (spacing x cells), y = 0.5 / cells, z = 1 / spacing, w = 1: on
float4 f4Sheet : register(c23);           // the blend sheet: xy = its size in texels; w = 1: read inside the tile
float4 f4Debug : register(c24);           // [debug] TerrainDebug 4: w = 1, a flat colour (rgb) with the sheet's alpha
// [terrain tiles] MixedCoastBlend: on a coast square of two or more land terrains with paired lists, each of those
// layers paints the whole land (terrain_sets.h, BlendSquare); here each is weighted by its share of the square's land
// corners. The plots (s9): r = terrain + 1, g = 1 where water, 0.5 on a peak plot, b = the paired land terrain's rank by
// layer order (0: none), a = 1 where the square with this plot at its south-west corner blends. A peak plot keeps its
// terrain and rank, as the engine builds that terrain's layer there. Mesa, the peak layer, blends the same way by the peak
// plots, its share taken of all the land corners, as it's drawn over them all.
sampler2D MixPlots : register(s9);
float4 f4Mix : register(c25);        // x = this layer's terrain + 1, y = its rank, z = 1: the peak layer, w = 1: weight it
float4 f4MixToPlot : register(c26);  // world xy -> plot coordinates (plot centres at whole numbers): x = scale, yz = offset
float4 f4MixSize : register(c27);    // the map: xy = its size in plots, zw = 1 where it wraps

// Plot j's data (wrapped onto the map already); off the map, s9's border: water, as the heightmap counts it.
float4 MixPlot(float2 j)
{
    return tex2Dlod(MixPlots, float4((j + 0.5) / f4MixSize.xy, 0, 0));
}

// This layer's weight at world xy (at: the same point taken inside the triangle, which picks the square). Corners SW,
// SE, NW, NE, bilinear between them. Drawn one over another in layer order, the lowest paired terrain whole and each
// higher one at its share of the paired land among it and those below, every terrain ends up weighted by its share of
// the paired land corners. Along an edge only its two corners count, so the squares either side agree.
float MixWeight(float2 world, float2 at)
{
    float2 i0 = floor(at * f4MixToPlot.x + f4MixToPlot.yz);
    float2 f = saturate(world * f4MixToPlot.x + f4MixToPlot.yz - i0);
    float2 i1 = i0 + 1, s = f4MixSize.xy;
    float2 j0 = lerp(i0, i0 - s * floor(i0 / s), f4MixSize.zw), j1 = lerp(i1, i1 - s * floor(i1 / s), f4MixSize.zw);
    float4 c0 = MixPlot(j0), c1 = MixPlot(float2(j1.x, j0.y)), c2 = MixPlot(float2(j0.x, j1.y)), c3 = MixPlot(j1);
    if (c0.a < 0.5)
        return 1;  // not a blended square
    float4 bw = float4((1 - f.x) * (1 - f.y), f.x * (1 - f.y), (1 - f.x) * f.y, f.x * f.y);
    float4 mark = float4(c0.g, c1.g, c2.g, c3.g);
    float4 land = 1 - step(0.75, mark);
    float4 terrain = floor(float4(c0.r, c1.r, c2.r, c3.r) * 255 + 0.5);
    float4 rank = floor(float4(c0.b, c1.b, c2.b, c3.b) * 255 + 0.5) * land;
    float4 own = lerp((1 - step(0.5, abs(terrain - f4Mix.x))) * land, step(0.25, mark) * land, f4Mix.z);
    float4 lower = lerp(step(0.5, rank) * (1 - step(f4Mix.y - 0.5, rank)), land * (1 - own), f4Mix.z);
    if (dot(own, 1) == 0 || dot(lower, 1) == 0)
        return 1;  // not at this square's land corners (an overlay), or the lowest paired terrain: drawn whole
    return dot(bw, own) / max(dot(bw, own + lower), 1e-5);
}

// [terrain tiles] PlotStamps<n>Textures: this layer (the stamped terrain's own) paints each plot's stamp, so the lightmap,
// shadows and fog of war below apply. A stamp reaches its plot and one plot round it, so a square shows those of its
// four corner plots; the part of a stamp in the next square is that square's corner's, read at the same place, so it
// runs on across the edge. Where stamps overlap they mix by their alphas, the same in any order: along a square's edge
// only the two corners on it count (a stamp's alpha is 0 at its own edge), so both squares draw the same there. A stamp
// is square on the map, turned as the heights are; row 0 is north. Each plot says which layer its stamp is painted on,
// and a layer paints only its own. A set going by feature paints over the layer (f4StampLayer.y): where the painting's
// alpha is 0 the layer draws as it would. So does a stamp with no painting, under the others. A set going by terrain
// has the layer to itself: its alpha is the paintings'. A painting has its own light and grain: where it shows, the terrain's detail
// texture (added to the colour, and bumping the normal) gives way to a neutral grey, but for f4StampToPlot.w of it.
sampler2D StampPlots : register(s10);    // r x 255: the plot's atlas cell + 1, 0 no stamp, 255 a stamp with no painting;
                                         // g x 255: the layer it's painted on
sampler2D StampColours : register(s11);  // the paintings, a cell each
float4 f4Stamp : register(c28);        // xy = the atlas's cells across and down, z = 1: the grid sheet, w = 1: paint
float4 f4StampToPlot : register(c29);  // as f4MixToPlot; w = how much of the detail texture shows on a painting
float4 f4StampSize : register(c30);    // as f4MixSize
float4 f4StampLayer : register(c31);   // x = this layer's number, y = 1: paint over its blend, z = 1: multiply by the light

// [terrain tiles] JigsawPiecesNPaint: a jigsaw set's terrain drawn solid where its pieces rise, so a dune's slopes show
// that terrain and not the blend of the terrains round it (whose sheet covers only part of a square near its corners).
// s12: how much the set covers the ground, a channel a painted set; this layer's alpha is at least that much.
sampler2D JigsawCover : register(s12);
float4 f4Cover : register(c33);     // the channel of s12 that is this layer's set (all 0: not painted)
float4 f4CoverMap : register(c34);  // world xy -> s12's uv: xy = scale, zw = offset

// Corner plot i's painting added in: j, the plot on the map (off it, s10's border says no stamp); p, plot coordinates;
// the derivatives of the atlas's coordinates.
void StampCorner(float2 i, float2 j, float2 p, float2 dx, float2 dy, inout float4 sum, inout float rest,
                 inout float painted, inout float plain)
{
    float2 plot = tex2Dlod(StampPlots, float4((j + 0.5) / f4StampSize.xy, 0, 0)).rg * 255;
    float v = floor(plot.x + 0.5);
    if (abs(plot.y - f4StampLayer.x) > 0.5)
        return;
    if (v > 254.5)
        plain = 1;
    if (v < 0.5 || v > 254.5)
        return;
    float row = floor((v - 1) / f4Stamp.x);
    float2 local = saturate(float2(p.x - i.x + 1, i.y + 1 - p.y) * 0.5);
    float4 s = tex2Dgrad(StampColours, (float2(v - 1 - row * f4Stamp.x, row) + local) / f4Stamp.xy, dx, dy);
    sum += float4(s.rgb * s.a, s.a);
    rest *= 1 - s.a;
    painted = 1;
}

// What's left of the blend (b) with this square's paintings on it; world, as MixWeight; dpx, dpy: the plot coordinates'
// derivatives; shown: how much of a painting shows here.
float4 StampColour(float4 b, float2 world, float2 at, float2 dpx, float2 dpy, out float shown)
{
    shown = 0;
    float2 p = world * f4StampToPlot.x + f4StampToPlot.yz;
    float2 i0 = floor(at * f4StampToPlot.x + f4StampToPlot.yz);
    float2 dx = dpx * float2(0.5, -0.5) / f4Stamp.xy, dy = dpy * float2(0.5, -0.5) / f4Stamp.xy;
    float2 i1 = i0 + 1, s = f4StampSize.xy;
    float2 j0 = lerp(i0, i0 - s * floor(i0 / s), f4StampSize.zw), j1 = lerp(i1, i1 - s * floor(i1 / s), f4StampSize.zw);
    float4 sum = 0;
    float rest = 1, painted = 0, plain = 0;
    StampCorner(i0, j0, p, dx, dy, sum, rest, painted, plain);
    StampCorner(float2(i1.x, i0.y), float2(j1.x, j0.y), p, dx, dy, sum, rest, painted, plain);
    StampCorner(float2(i0.x, i1.y), float2(j0.x, j1.y), p, dx, dy, sum, rest, painted, plain);
    StampCorner(i1, j1, p, dx, dy, sum, rest, painted, plain);
    if (painted < 0.5)
        return b;
    float alpha = 1 - rest;
    shown = alpha;
    float3 colour = sum.rgb / max(sum.a, 1e-4);
    if (f4Stamp.z > 0)
    {
        // The grid sheet draws its lines into the tile, across the middle of the square (BtS's plot borders): the same
        // on the painting, which replaces the tile. As thin as the sheet's, and as faint when far off.
        float2 g = abs(frac(p) - 0.5);
        float fw = max(abs(dpx.x) + abs(dpy.x) + abs(dpx.y) + abs(dpy.y), 1e-5);
        colour += 0.08 * saturate((0.008 + 0.5 * fw - min(g.x, g.y)) / fw) * min(1, 0.016 / fw);
    }
    if (plain > 0.5 || f4StampLayer.y > 0.5)
    {
        float over = alpha + b.a * (1 - alpha);
        return float4((colour * alpha + b.rgb * b.a * (1 - alpha)) / max(over, 1e-4), over);
    }
    return float4(colour, alpha);
}

// The sheet's texture coordinates kept inside this pixel's tile (at: the coordinates at the centroid, inside the
// triangle; uv: at the pixel's centre, for the derivatives): one texel of the next coarser mip than the widest
// footprint reads in from its edges (that covers bilinear, trilinear and anisotropic filtering's reach). The
// derivatives are per triangle, so they don't jump where squares (tiles) meet.
float2 SheetCoords(float2 uv, float2 at)
{
    float tilePx = max(f4Sheet.x * 0.25, 1);
    float2 tiles = float2(4, max(f4Sheet.y / tilePx, 1));
    float2 t = floor(at * tiles);
    float2 px = uv * f4Sheet.xy;
    float lod = max(0, log2(max(length(ddx(px)), length(ddy(px)))));
    float inset = min(0.5, exp2(ceil(lod)) / tilePx);
    return lerp(uv, (t + clamp(at * tiles - t, inset, 1 - inset)) / tiles, f4Sheet.w);
}
#endif

struct VSOut
{
    float4 pos : POSITION;
    float2 base : TEXCOORD0;
    float2 fow : TEXCOORD1;
    float2 lightmap : TEXCOORD2;
    float2 detail : TEXCOORD3;
    float4 shadow : TEXCOORD4;
    float3 world : TEXCOORD5;    // the world position (z: TerrainShading mesh's slopes)
#ifdef SM3
    float2 baseAt : TEXCOORD6;   // the base coordinates again, read at the centroid
    float2 worldAt : TEXCOORD7;  // and the world position (MixWeight's square)
#endif
};

VSOut VSMain(float3 pos : POSITION, float2 uv0 : TEXCOORD0, float2 uv1 : TEXCOORD1)
{
    VSOut o;
    float4 p = float4(pos, 1);
    o.pos = mul(p, mtxWorldViewProj);
    float4 world = float4(mul(p, mtxWorld), 1);
    o.fow = mul(world, mtxFOW);
    o.lightmap = mul(world, mtxLightmap);
    o.detail = uv1 * fDetailTexScaling;
    o.base = uv0;
#ifdef SM3
    o.baseAt = uv0;
    o.worldAt = world.xy;
#endif
    o.shadow = mul(world, mtxShadow);
    o.world = world.xyz;
    return o;
}

// [lighting] TerrainLeastLight: the ground is never darker than f, its own colours (texture x detail x 2, as the
// multiplied stamps are lit) x the least light (x the fog of war, so none on unexplored ground). The terrain's light
// is added to its colours, so where it's weakest a dark texture goes to black whatever the light's colours, in wide
// even patches; this way the texture's pattern still shows there, only its darkest specks near black. A soft toe,
// not a cut-off: 0 becomes f, f becomes 1.25 f, and from 2 f up nothing changes, the slope rising smoothly from 0 to
// 1 between. Applied last, so it holds in shadow too. Shader Model 2 has no room for the toe (ps_2_0's 64
// instructions): there it's a plain minimum.
float3 Floor(float3 x, float3 f)
{
#ifdef SM3
    float3 under = max(0, 2 * f - x);
    return x + under * under / max(4 * f, 1e-5);
#else
    return max(x, f);
#endif
}

float4 PSMain(float2 base : TEXCOORD0, float2 fow : TEXCOORD1, float2 lightmap : TEXCOORD2, float2 detail : TEXCOORD3,
              float4 shadow : TEXCOORD4, float3 world : TEXCOORD5
#ifdef SM3
              , float2 baseAt : TEXCOORD6_centroid, float2 worldAt : TEXCOORD7_centroid
#endif
              ) : COLOR
{
    float2 worldXY = world.xy;
#ifdef SM3
    float2 sheetUV = SheetCoords(base, baseAt);
    float2 baseDx = ddx(base), baseDy = ddy(base);
    float4 b = tex2Dgrad(TerrainBase, sheetUV, baseDx, baseDy);
    if (f4Mix.w > 0)
        b.a *= MixWeight(worldXY, worldAt);
    if (dot(f4Cover, 1) > 0)
    {
        float cover = dot(tex2Dlod(JigsawCover, float4(worldXY * f4CoverMap.xy + f4CoverMap.zw, 0, 0)), f4Cover);
        if (cover > b.a)
        {
            // Drawn more solidly than the sheet says: the extra from the sheet's first opaque tile (cell 14, BtS's
            // TextureBlend15 first entry), at the same place in it, since a sheet's colour where its alpha is 0 can be
            // anything (black in some, and in a mip chain filtered with the alpha).
            float2 tiles = float2(4, f4Sheet.y > 0 ? max(f4Sheet.y / max(f4Sheet.x * 0.25, 1), 1) : 8);
            float2 local = sheetUV * tiles - floor(baseAt * tiles);
            float3 solid = tex2Dgrad(TerrainBase, (float2(2, 3) + local) / tiles, baseDx, baseDy).rgb;
            b.rgb = (b.rgb * b.a + solid * (cover - b.a)) / cover;
            b.a = cover;
        }
    }
    float2 stampP = worldXY * f4StampToPlot.x;
    float2 stampDx = ddx(stampP), stampDy = ddy(stampP);
    float painted = 0;
    if (f4Stamp.w > 0)
        b = StampColour(b, worldXY, worldAt, stampDx, stampDy, painted);
#else
    float4 b = tex2D(TerrainBase, base);
#endif
    float3 lm = tex2D(TerrainLightmap, lightmap).rgb;
    float amount = dot((2 * lm - f4BakedAmbient.rgb) * f4BakedSunInv.rgb, 1.0 / 3);
    float2 grid = worldXY * f4NormalMap.x + f4NormalMap.y;
    float4 nm = tex2D(TerrainNormals, grid);
    float3 n = nm.rgb * 2 - 1;
    float known = f4NormalMap.z * nm.a;
#ifdef SM3
    if (f4Fine.w > 0)
    {
        // the nearest cell's own texel (read at its centre, so exactly) says whether the fine grid holds this ground
        float2 cell = floor(worldXY * f4Fine.z + 0.5);
        float own = tex2Dlod(FineNormals, float4((cell + 0.5) * (2 * f4Fine.y), 0, 0)).a * 255;
        float2 block = floor(cell / 1024);
        float2 m = block - float2(16, 8) * floor(block / float2(16, 8));
        if (abs(own - (1 + m.x + 16 * m.y)) < 0.5)
        {
            n = normalize(tex2D(FineNormals, worldXY * f4Fine.x + f4Fine.y).rgb * 2 - 1);
            known = f4NormalMap.z;
        }
    }
    if (f4Shading.y > 0)
    {
        // the triangle's own slope: its plane through the pixel's world position, turned to face up
        float3 tri = cross(ddx(world), ddy(world));
        float len = length(tri);
        if (len > 1e-12)
        {
            tri *= (tri.z < 0 ? -1.0 : 1.0) / len;
            // BtS's heights are whole numbers, terraces a unit high: a triangle's slope can be out by up to one unit a
            // vertex step on each axis (c22.z), which shows as contour lines. So the triangle's slope is taken only
            // where it differs from the smooth normals' by more than that: at real edges, such as dune crests.
            float2 gTri = -tri.xy / max(tri.z, 0.1), gSmooth = -n.xy / max(n.z, 0.1);
            float edge = known > 0 ? smoothstep(1.5 * f4Shading.z, 3.0 * f4Shading.z, length(gTri - gSmooth)) : 1;
            n = normalize(lerp(known > 0 ? n : tri, tri, edge * f4Shading.y));
            known = f4NormalMap.z;
        }
    }
#endif
    float relit = amount + known * (dot(n, f4LightNew.xyz) - dot(n, f4LightBaked.xyz));
    amount = lerp(relit, dot(n, f4LightNew.xyz), known * f4Shading.x);
    // Detail normals: a slope in the detail texture's tangent space (x along +u, y along -v), into the world.
    float3 d = tex2D(TerrainDetail, detail).rgb;
    const float3 kLuma = float3(0.299, 0.587, 0.114);
    float h = dot(d, kLuma);
#ifdef SM3
    // Only what's in use is read: a detail texture's bumps come from its normal map or from its brightness, never both,
    // and neither with DetailNormals off. Gradients taken outside the branches, so the reads filter as tex2D's would.
    const float2 detailDx = ddx(detail), detailDy = ddy(detail);
    float2 slope = 0;
    [branch] if (f4DetailNormal.y != 0)
    {
        float2 made = float2(h - dot(tex2Dgrad(TerrainDetail, detail + float2(f4DetailNormal.z, 0), detailDx, detailDy).rgb, kLuma),
                             dot(tex2Dgrad(TerrainDetail, detail + float2(0, f4DetailNormal.w), detailDx, detailDy).rgb, kLuma) - h);
        slope = f4DetailNormal.y * made;
    }
    [branch] if (f4DetailNormal.x != 0)
        slope += f4DetailNormal.x * (tex2Dgrad(DetailNormals, detail, detailDx, detailDy).rg * 2 - 1);
#else
    float2 made = float2(h - dot(tex2D(TerrainDetail, detail + float2(f4DetailNormal.z, 0)).rgb, kLuma),
                         dot(tex2D(TerrainDetail, detail + float2(0, f4DetailNormal.w)).rgb, kLuma) - h);
    float2 slope = f4DetailNormal.x * (tex2D(DetailNormals, detail).rg * 2 - 1) + f4DetailNormal.y * made;
#endif
#ifdef SM3
    float detailShown = 1 - painted * (1 - f4StampToPlot.w);
    d = lerp(0.5, d, detailShown);
    slope *= detailShown;
#endif
    float3 flat = lerp(float3(0, 0, 1), n, known);
    float2 worldSlope = slope.x * f4DetailAxes.xy - slope.y * f4DetailAxes.zw;
    float3 bumped = normalize(flat + float3(worldSlope, 0));
    amount = max(0, amount + dot(bumped, f4LightNew.xyz) - dot(flat, f4LightNew.xyz));
    lm = lerp(lm, saturate(0.5 * (f4Ambient.rgb + f4Sun.rgb * amount)), f4Relight.x);
    float3 colour = b.rgb + d + lm - 1;
#ifdef SM3
    // The sum can't go much below lm - 0.5 at a colour of 0: multiplied by the light, black stays black in any light.
    colour = lerp(colour, b.rgb * lm * 2, painted * f4StampLayer.z);
#endif
    // BtS's output is clamped to 1 before blending; clamp first so bright ground darkens by the same fraction.
    float3 fog = tex2D(TerrainFOWar, fow).rgb;
    float3 lit = saturate(fog * colour);
    // Objects' shadows and hills' shadows: the darker of the two (no double darkening where they overlap).
#ifdef SM3
    // Each shadow read only while it can darken anything (objects' shadows on; hill shadows on and darkening).
    float objects = 1;
    const float2 shadowUV = shadow.xy / shadow.w;
    const float2 shadowDx = ddx(shadowUV), shadowDy = ddy(shadowUV);
    [branch] if (f4Shadow.z != 0)
        objects = lerp(1, tex2Dgrad(ShadowMap, shadowUV, shadowDx, shadowDy).r, f4Shadow.z);
    float hills = 1;
    const float hillDarkness = f4Shadow.x * f4NormalMap.w;
    const float2 hillUV = worldXY * f4HillGrid.x + f4HillGrid.yz;
    const float2 hillDx = ddx(hillUV), hillDy = ddy(hillUV);
    [branch] if (hillDarkness != 0)
        hills = 1 - hillDarkness * tex2Dgrad(HillShadows, hillUV, hillDx, hillDy).a;
#else
    float objects = lerp(1, tex2Dproj(ShadowMap, shadow).r, f4Shadow.z);
    float hills = 1 - f4Shadow.x * f4NormalMap.w * tex2D(HillShadows, worldXY * f4HillGrid.x + f4HillGrid.yz).a;
#endif
#ifdef SM3
    if (f4Debug.w > 0)
        return float4(f4Debug.rgb, b.a);
#endif
    return float4(Floor(lit * min(objects, hills), (2 * f4Shadow.w) * fog * b.rgb * d), b.a);
}
