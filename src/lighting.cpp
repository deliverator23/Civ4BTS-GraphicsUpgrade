#include "lighting.h"

#include <algorithm>
#include <cstring>
#include <cmath>
#include <vector>

#include "tree_hills_ps.h"
#include "tree_lit_vs.h"

namespace
{
// BtS's ContourShader tree vertex shader, whose copy tree_lit.hlsl is.
const uint64_t kTreeVs = 0x3bdd40e63347e93full;  // instruction-only fingerprint (ShaderInfo::codeHash)
const uint64_t kTreePs = 0x10079b7af9336f5dull;  // its pixel shader (ps_1_1: base x fog of war x colour, texkill t2)
// Sampler states for the hill mask on s6, as the terrain reads it: bilinear, no mips; outside the ground it covers, no
// shadow (border: alpha 0).
const D3DTEXTURESTAGESTATETYPE kScaledStates[8] = {D3DTSS_COLOROP,   D3DTSS_COLORARG1, D3DTSS_COLORARG2,
                                                  D3DTSS_ALPHAOP,   D3DTSS_ALPHAARG1, D3DTSS_ALPHAARG2,
                                                  D3DTSS_RESULTARG, D3DTSS_TEXTURETRANSFORMFLAGS};
const D3DSAMPLERSTATETYPE kHillSamplerStates[8] = {D3DSAMP_ADDRESSU,  D3DSAMP_ADDRESSV,  D3DSAMP_ADDRESSW,
                                                   D3DSAMP_BORDERCOLOR, D3DSAMP_MAGFILTER, D3DSAMP_MINFILTER,
                                                   D3DSAMP_MIPFILTER, D3DSAMP_SRGBTEXTURE};
const DWORD kHillSamplerValues[8] = {D3DTADDRESS_BORDER, D3DTADDRESS_BORDER, D3DTADDRESS_BORDER, 0x00FFFFFF,
                                     D3DTEXF_LINEAR,     D3DTEXF_LINEAR,     D3DTEXF_NONE,       FALSE};
}

Lighting::Lighting(IDirect3DDevice9* device) : m_dev(device)
{
    if (g_config.litEffectsAll)
        Log::Write("settings: [lighting] LitEffectTextures: * (every blended, unlit effect takes the light)");
    else
        m_effectTextures.Load(g_config.litEffectTextures, "[lighting] LitEffectTextures");
    m_groundLitTextures.Load(g_config.groundLitTextures, "[lighting] GroundLitTextures");
    if (g_config.buildingLightRange > 1.001f)
        Log::Write("settings: [lighting] BuildingLightRange: buildings, improvements and resources lit up to %.2f "
                   "times their textures' colours", g_config.buildingLightRange);
    if (g_config.terrainLeastLight > 0)
        Log::Write("settings: [lighting] TerrainLeastLight: visible terrain lit at least %.0f/255 of its colours",
                   g_config.terrainLeastLight * 255);
}

void Lighting::Set(bool vs, int reg, const float* rgb)
{
    if (reg < 0 || m_count >= 12)
        return;
    Saved& s = m_saved[m_count];
    s.vs = vs;
    s.reg = static_cast<UINT>(reg);
    HRESULT hr = vs ? m_dev->GetVertexShaderConstantF(s.reg, s.value, 1) : m_dev->GetPixelShaderConstantF(s.reg, s.value, 1);
    if (FAILED(hr))
        return;
    ++m_count;
    const float v[4] = {rgb[0], rgb[1], rgb[2], s.value[3]};
    if (vs)
        m_dev->SetVertexShaderConstantF(s.reg, v, 1);
    else
        m_dev->SetPixelShaderConstantF(s.reg, v, 1);
}

// The keyframes either side of pos (0 .. count), wrapping round from the last to the first, and how far between them.
static void CycleSpan(const std::vector<Config::LightCycleKey>& keys, double pos, double count,
                      const Config::LightCycleKey*& a, const Config::LightCycleKey*& b, double& t)
{
    size_t next = 0;
    while (next < keys.size() && keys[next].step <= pos)
        ++next;
    a = &keys[(next + keys.size() - 1) % keys.size()];
    b = &keys[next % keys.size()];
    double from = a->step, to = b->step;
    if (to <= from)
        to += count;  // across the end of the cycle
    double at = pos < from ? pos + count : pos;
    t = to > from ? (at - from) / (to - from) : 0;
}

// The colour at position pos (0 .. count) of a cycle: a straight blend between the keyframes either side.
static void CycleColour(const std::vector<Config::LightCycleKey>& keys, double pos, double count, float* out)
{
    if (keys.empty())
        return;
    const Config::LightCycleKey *a, *b;
    double t;
    CycleSpan(keys, pos, count, a, b, t);
    for (int i = 0; i < 3; ++i)
        out[i] = static_cast<float>(a->value[i] + (b->value[i] - a->value[i]) * t);
}

// The sun's travel direction from angle keyframes: azimuth the shorter way round, elevation straight, so the sun moves
// round the sky (a circle, or an ellipse with the elevation changing) instead of swinging back across it.
static void CycleSunAngles(const std::vector<Config::LightCycleKey>& keys, double pos, double count, float* dir)
{
    const Config::LightCycleKey *a, *b;
    double t;
    CycleSpan(keys, pos, count, a, b, t);
    double turn = std::fmod(b->value[0] - a->value[0], 360.0);
    if (turn > 180)
        turn -= 360;
    else if (turn < -180)
        turn += 360;
    const double kDeg = 3.14159265358979 / 180;
    const double az = (a->value[0] + turn * t) * kDeg, el = (a->value[1] + (b->value[1] - a->value[1]) * t) * kDeg;
    // Light comes from (cos el cos az, cos el sin az, sin el); it travels the other way.
    dir[0] = static_cast<float>(-std::cos(el) * std::cos(az));
    dir[1] = static_cast<float>(-std::cos(el) * std::sin(az));
    dir[2] = static_cast<float>(-std::sin(el));
}

// Perceived brightness of a colour (Rec. 601 weights).
static float Brightness(const float* c)
{
    return 0.299f * c[0] + 0.587f * c[1] + 0.114f * c[2];
}

// The sun path's direction (the way the light travels) at a step of the cycle: SunMiddayFrom, SunMiddayHeight,
// SunriseHeight and MoonHeight. Midday at half the cycle, midnight at 0; sunrise and sunset a quarter either side of
// midday; clockwise round the sky.
static void SunPathDirection(double pos, double count, float dir[3])
{
    const double kPi = 3.14159265358979, kDeg = kPi / 180;
    const double x = std::cos(kPi * (pos - count / 2) / (count / 2));  // 1 midday, 0 sunrise/sunset, -1 midnight
    const double low = g_config.sunriseHeight;
    const double el = x >= 0 ? low + (g_config.sunMiddayHeight - low) * x : low + (g_config.moonHeight - low) * -x;
    const double bearing = g_config.sunMiddayFrom + 360.0 * (pos - count / 2) / count;  // clockwise
    const double az = (90.0 - bearing) * kDeg;  // compass bearing -> anticlockwise from east (+x)
    dir[0] = static_cast<float>(-std::cos(el * kDeg) * std::cos(az));
    dir[1] = static_cast<float>(-std::cos(el * kDeg) * std::sin(az));
    dir[2] = static_cast<float>(-std::sin(el * kDeg));
}

void Lighting::NewFrame()
{
    // The cycle's own clock: it moves on only while the cycle runs and the world is on screen, so pausing it,
    // turning the lighting off, menus and loading screens leave the light where it is.
    ++m_frame;  // TerrainConstants works its light out again
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (!m_frequency.QuadPart)
    {
        QueryPerformanceFrequency(&m_frequency);
        m_last = now;
    }
    m_cycleActive = enabled && g_config.lightCycleOn;
    if (m_cycleActive && !cyclePaused && m_worldThisFrame)
        m_cycleSeconds += static_cast<double>(now.QuadPart - m_last.QuadPart) / m_frequency.QuadPart;
    m_last = now;
    m_worldThisFrame = false;
    m_cycleDirActive = false;
    m_shadowScale = 1.0f;
    if (!m_cycleActive)
    {
        // The cycle isn't running (LightCycleOn=0, or the lighting is off): with a sun path, the sun stands where the
        // path has it at LightCycleStartStep, and [shadows] SunDirection is left unused.
        if (g_config.sunPath && g_config.lightCycleStepCount > 0)
        {
            SunPathDirection(g_config.lightCycleStart, g_config.lightCycleStepCount, m_cycleDir);
            m_cycleDirActive = true;
            if (!m_loggedFixedSun)
            {
                m_loggedFixedSun = true;
                Log::Write("lighting: sun fixed on the sun path at step %g of %g (from %g degrees at midday, %g up): "
                           "direction %.3f,%.3f,%.3f", g_config.lightCycleStart, g_config.lightCycleStepCount,
                           g_config.sunMiddayFrom, g_config.sunMiddayHeight, m_cycleDir[0], m_cycleDir[1], m_cycleDir[2]);
            }
        }
        return;
    }
    const double seconds = m_cycleSeconds;
    const double count = g_config.lightCycleStepCount;
    double pos = std::fmod(g_config.lightCycleStart + seconds / g_config.lightCycleTime * count, count);
    CycleColour(g_config.lightCycle, pos, count, m_cycleSun);
    CycleColour(g_config.lightCycleAmbient, pos, count, m_cycleAmbient);
    if (g_config.sunPath)
    {
        SunPathDirection(pos, count, m_cycleDir);
        m_cycleDirActive = true;
    }
    else if (!g_config.lightCycleAngles.empty())
    {
        CycleSunAngles(g_config.lightCycleAngles, pos, count, m_cycleDir);
        m_cycleDirActive = true;
    }
    else if (!g_config.lightCycleDirection.empty())
    {
        // Blend the directions either side, then back to unit length (two opposite ones would cancel: keep the last).
        float dir[3];
        CycleColour(g_config.lightCycleDirection, pos, count, dir);
        float len = std::sqrt(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
        if (len > 1e-3f)
            for (int i = 0; i < 3; ++i)
                m_cycleDir[i] = dir[i] / len;
        m_cycleDirActive = len > 1e-3f || m_cycleDir[2] != 0;
    }
    if (g_config.shadowsFollowSun && !g_config.lightCycle.empty())
    {
        if (m_brightestSun < 0)
        {
            m_brightestSun = 0;
            for (const auto& k : g_config.lightCycle)
                m_brightestSun = (std::max)(m_brightestSun, Brightness(k.value));
        }
        m_shadowScale = m_brightestSun > 0 ? (std::min)(1.0f, Brightness(m_cycleSun) / m_brightestSun) : 1.0f;
    }
    m_cyclePos = pos;
    if (!m_loggedCycle)
    {
        m_loggedCycle = true;
        Log::Write("lighting: light cycle, %zu sun, %zu ambient, %zu direction and %zu sun angle keyframes over %g "
                   "steps, %g s per cycle, starting at step %g%s", g_config.lightCycle.size(),
                   g_config.lightCycleAmbient.size(), g_config.lightCycleDirection.size(),
                   g_config.lightCycleAngles.size(), count, g_config.lightCycleTime, g_config.lightCycleStart,
                   g_config.shadowsFollowSun && !g_config.lightCycle.empty() ? "; shadows follow the sun" : "");
        if (g_config.sunPath)
            Log::Write("lighting: sun path from %g degrees (compass) at midday; %g degrees up at midday, %g at sunrise "
                       "and sunset, the moon %g at midnight", g_config.sunMiddayFrom, g_config.sunMiddayHeight,
                       g_config.sunriseHeight, g_config.moonHeight);
    }
    // Each whole step as the cycle reaches it, so the log shows it moving.
    int whole = static_cast<int>(pos);
    if (whole != m_loggedStep)
    {
        m_loggedStep = whole;
        Log::Write("lighting: cycle step %d, %s", whole, Describe().c_str());
    }
}

const float* Lighting::WaterSun()
{
    if (!enabled || !SunSet(kLightWater))
        return nullptr;
    const float* sun = Sun(kLightWater);
    if (!g_config.moonGlintSet || !CyclesSun(kLightWater))
        return sun;
    // Night: nothing until a sixth of the cycle before midnight (20 h of 24), all of it at midnight, nothing again
    // a sixth after (4 h): 2 x -cos - 1, with cos 1 at midday, 0 at sunrise and sunset, -1 at midnight.
    const double count = g_config.lightCycleStepCount, kPi = 3.14159265358979;
    const double night = (std::max)(0.0, (std::min)(1.0, -2.0 * std::cos(kPi * (m_cyclePos - count / 2) / (count / 2)) - 1.0));
    for (int i = 0; i < 3; ++i)
        m_waterSun[i] = static_cast<float>(sun[i] + (g_config.moonGlint[i] - sun[i]) * night);
    return m_waterSun;
}

const float* Lighting::DecalLight()
{
    if (!enabled)
        return nullptr;
    // The terrain's re-light (TerrainConstants): baked ambient, 1 / baked sun, ambient, sun, ..., towards the new sun,
    // towards the baked sun. Flat ground (z up) gets ambient + sun x the sun's height.
    float c[32];
    TerrainConstants(c, 0, 0);
    const float up = (std::max)(0.0f, c[22]), bakedUp = (std::max)(0.0f, c[26]);
    bool change = false;
    for (int i = 0; i < 3; ++i)
    {
        const float baked = g_config.bakedTerrainAmbient[i] + g_config.bakedTerrainSun[i] * bakedUp;
        const float now = c[8 + i] + c[12 + i] * up;
        m_decalLight[i] = baked > 0.001f ? (std::min)(2.0f, now / baked) : 1.0f;
        change = change || std::fabs(m_decalLight[i] - 1.0f) > 0.5f / 255;
    }
    return change ? m_decalLight : nullptr;
}

const float* Lighting::SkyLight()
{
    // Measured against the light the sky is as it is under: the light cycle's own midday ambient while the cycle sets
    // the ambient, else Colonization's own ambient (its SunLight), the light the sky texture goes with.
    static const float kColonizationAmbient[3] = {89 / 255.0f, 103 / 255.0f, 133 / 255.0f};
    float reference[3] = {kColonizationAmbient[0], kColonizationAmbient[1], kColonizationAmbient[2]};
    if (CyclesAmbient(kLightTerrain))
        CycleColour(g_config.lightCycleAmbient, g_config.lightCycleStepCount / 2.0, g_config.lightCycleStepCount,
                    reference);
    for (int i = 0; i < 3; ++i)
    {
        float r = enabled && AmbientSet(kLightTerrain) && reference[i] > 0 ? Ambient(kLightTerrain)[i] / reference[i]
                                                                           : 1.0f;
        m_skyLight[i] = (std::min)(4.0f, r * r);  // squared: the water works in squared colours
    }
    return m_skyLight;
}

std::string Lighting::Describe() const
{
    char buf[256] = {};
    int n = 0;
    if (!g_config.lightCycle.empty())
        n += snprintf(buf + n, sizeof(buf) - n, "sun %.0f,%.0f,%.0f", m_cycleSun[0] * 255, m_cycleSun[1] * 255,
                      m_cycleSun[2] * 255);
    if (!g_config.lightCycleAmbient.empty())
        n += snprintf(buf + n, sizeof(buf) - n, "%sambient %.0f,%.0f,%.0f", n ? ", " : "", m_cycleAmbient[0] * 255,
                      m_cycleAmbient[1] * 255, m_cycleAmbient[2] * 255);
    if (m_cycleDirActive)
        n += snprintf(buf + n, sizeof(buf) - n, "%sdirection %.3f,%.3f,%.3f", n ? ", " : "", m_cycleDir[0],
                      m_cycleDir[1], m_cycleDir[2]);
    if (m_shadowScale < 1.0f)
        snprintf(buf + n, sizeof(buf) - n, "%sshadows x%.2f", n ? ", " : "", m_shadowScale);
    return buf;
}

bool Lighting::Direction(int group, float* dir) const
{
    // LightDirection if set, else the shadows' SunDirection (MatchShadowDirection=1), else the game's own. Trees
    // have no light direction in BtS, so they take the shadows' sun then too. Rivers' and the terrain's light
    // directions aren't set directly (effect preshader, baked lightmap).
    if (group == kLightRiver || group == kLightTerrain)
        return false;
    const float* from = nullptr;
    if (g_config.haveLightDirection)
        from = g_config.lightDirection;
    else if (g_config.matchShadowDirection || group == kLightTree)
        from = SunDirection();
    else
        return false;
    float len = std::sqrt(from[0] * from[0] + from[1] * from[1] + from[2] * from[2]);
    for (int i = 0; i < 3; ++i)
        dir[i] = from[i] / (len > 0 ? len : 1);
    return true;
}

bool Lighting::EnsureTreeHillsShader()
{
    if (m_treeHillsPs || m_treeHillsFailed)
        return m_treeHillsPs != nullptr;
    std::vector<DWORD> code(sizeof(g_treeHillsPS) / 4);
    memcpy(code.data(), g_treeHillsPS, sizeof(g_treeHillsPS));
    ULONG before = DeviceRefs(m_dev);
    if (FAILED(m_dev->CreatePixelShader(code.data(), &m_treeHillsPs)))
    {
        m_treeHillsFailed = true;
        Log::Write("lighting: creating the trees' hill shadow shader failed; trees don't take the hills' shadows");
        return false;
    }
    m_internalRefs += DeviceRefs(m_dev) - before;
    Log::Write("lighting: trees take the hills' shadows");
    return true;
}

bool Lighting::EnsureTreeShader()
{
    if (m_treeVs || m_treeFailed)
        return m_treeVs != nullptr;
    std::vector<DWORD> code(sizeof(g_treeLitVS) / 4);
    memcpy(code.data(), g_treeLitVS, sizeof(g_treeLitVS));
    ULONG before = DeviceRefs(m_dev);
    if (FAILED(m_dev->CreateVertexShader(code.data(), &m_treeVs)))
    {
        m_treeFailed = true;
        Log::Write("lighting: creating the lit tree shader failed; trees stay unlit");
        return false;
    }
    m_internalRefs += DeviceRefs(m_dev) - before;
    return true;
}

void Lighting::ReleaseAll()
{
    if (m_treeHillsPs)
        m_treeHillsPs->Release();
    m_treeHillsPs = nullptr;
    m_treeHillsFailed = false;
    if (m_treeVs)
        m_treeVs->Release();  // no reference counting afterwards: this can be the device's last object
    m_treeVs = nullptr;
    m_internalRefs = 0;
    m_effectTextures.Clear();
    m_groundLitTextures.Clear();
}

bool Lighting::UnlitEffect()
{
    IDirect3DPixelShader9* ps = nullptr;
    m_dev->GetPixelShader(&ps);
    if (ps)
    {
        ps->Release();
        return false;
    }
    DWORD vblend = 0, ablend = 0, zwrite = 0, src = 0, dst = 0, op = 0, lighting = 0, fvf = 0;
    m_dev->GetRenderState(D3DRS_VERTEXBLEND, &vblend);
    m_dev->GetRenderState(D3DRS_ALPHABLENDENABLE, &ablend);
    m_dev->GetRenderState(D3DRS_ZWRITEENABLE, &zwrite);
    m_dev->GetRenderState(D3DRS_SRCBLEND, &src);
    m_dev->GetRenderState(D3DRS_DESTBLEND, &dst);
    m_dev->GetRenderState(D3DRS_BLENDOP, &op);
    // Blended without depth writes, not skinned (BtS's selection circle is vertex-blended). Additive (SRCALPHA/ONE,
    // ONE/ONE) or alpha-blended: the colour it adds scales with the light. Multiplying ones (ZERO/INVSRCCOLOR) darken
    // what is already lit.
    const bool blendOk = (src == D3DBLEND_SRCALPHA || src == D3DBLEND_ONE) &&
                         (dst == D3DBLEND_ONE || dst == D3DBLEND_INVSRCALPHA) && op == D3DBLENDOP_ADD;
    if (vblend != D3DVBF_DISABLE || !ablend || zwrite || !blendOk)
        return false;
    m_dev->GetFVF(&fvf);
    // Unlit: no lighting, or lighting that only adds the material's emissive colour (the lights add nothing).
    m_dev->GetRenderState(D3DRS_LIGHTING, &lighting);
    if (lighting)
    {
        D3DMATERIAL9 m = {};
        DWORD colorVertex = FALSE, diffuseSrc = D3DMCS_MATERIAL, ambientSrc = D3DMCS_MATERIAL, specular = FALSE;
        m_dev->GetMaterial(&m);
        m_dev->GetRenderState(D3DRS_COLORVERTEX, &colorVertex);
        m_dev->GetRenderState(D3DRS_DIFFUSEMATERIALSOURCE, &diffuseSrc);
        m_dev->GetRenderState(D3DRS_AMBIENTMATERIALSOURCE, &ambientSrc);
        m_dev->GetRenderState(D3DRS_SPECULARENABLE, &specular);
        // A vertex colour as the diffuse or ambient source lets the lights in, unless the vertices have no such colour
        // (Direct3D then takes the material's; with a vertex declaration, assume they have it).
        auto fromVertex = [&](DWORD src) {
            return colorVertex && ((src == D3DMCS_COLOR1 && (!fvf || (fvf & D3DFVF_DIFFUSE))) ||
                                   (src == D3DMCS_COLOR2 && (!fvf || (fvf & D3DFVF_SPECULAR))));
        };
        auto dark = [](const D3DCOLORVALUE& c) { return c.r < 0.5f / 255 && c.g < 0.5f / 255 && c.b < 0.5f / 255; };
        if (fromVertex(diffuseSrc) || fromVertex(ambientSrc) || !dark(m.Diffuse) || !dark(m.Ambient) ||
            (specular && !dark(m.Specular)))
            return false;
    }
    // In the world: not pre-transformed (screen positions), and seen through a perspective camera rather than the
    // interface's orthographic one.
    if ((fvf & D3DFVF_POSITION_MASK) == D3DFVF_XYZRHW)
        return false;
    if (!fvf)
    {
        IDirect3DVertexDeclaration9* decl = nullptr;
        m_dev->GetVertexDeclaration(&decl);
        if (decl)
        {
            D3DVERTEXELEMENT9 elements[MAXD3DDECLLENGTH + 1];
            UINT count = MAXD3DDECLLENGTH + 1;
            bool screen = false;
            if (SUCCEEDED(decl->GetDeclaration(elements, &count)))
                for (UINT i = 0; i < count && elements[i].Stream != 0xFF; ++i)
                    screen = screen || elements[i].Usage == D3DDECLUSAGE_POSITIONT;
            decl->Release();
            if (screen)
                return false;
        }
    }
    D3DMATRIX proj;
    if (FAILED(m_dev->GetTransform(D3DTS_PROJECTION, &proj)) || std::fabs(proj._34) < 1e-4f ||
        std::fabs(proj._44) > 1e-4f)
        return false;
    // Listed (any stage), or every one.
    if (g_config.litEffectsAll)
        return true;
    for (DWORD stage = 0; stage < 8; ++stage)
    {
        IDirect3DBaseTexture9* base = nullptr;
        if (FAILED(m_dev->GetTexture(stage, &base)) || !base)
            continue;
        const bool listed = m_effectTextures.Contains(base);
        base->Release();
        if (listed)
            return true;
    }
    return false;
}

bool Lighting::DrawEffect(const std::function<HRESULT()>& draw, HRESULT& hr)
{
    if (!enabled || (!g_config.litEffectsAll && g_config.litEffectTextures.empty()) || !UnlitEffect())
        return false;
    const float* light = DecalLight();
    if (!light)
        return false;  // the light as BtS baked it: the effect as it is
    ScaledStage scaled;
    if (!BeginScaled(light, scaled, "effect", m_loggedEffect))
        return false;
    hr = draw();
    EndScaled(scaled);
    return true;
}

bool Lighting::UnlitShipPart()
{
    // Vertex-blended (a ship's fixed-function part), lighting on but no light enabled: its colour is its texture's
    // alone (BtS paints the sails' shading in), so changing the lights' colours can't reach it.
    DWORD vblend = D3DVBF_DISABLE, lighting = FALSE;
    m_dev->GetRenderState(D3DRS_VERTEXBLEND, &vblend);
    m_dev->GetRenderState(D3DRS_LIGHTING, &lighting);
    if (vblend == D3DVBF_DISABLE || !lighting)
        return false;
    for (DWORD i : m_slots)
    {
        BOOL on = FALSE;
        if (SUCCEEDED(m_dev->GetLightEnable(i, &on)) && on)
            return false;
    }
    return true;
}

bool Lighting::BeginScaled(const float* light, ScaledStage& s, const char* what, bool& logged)
{
    s.on = false;
    // The first unused texture stage, if the stages before it don't use the texture factor themselves.
    if (!m_maxStages)
    {
        D3DCAPS9 caps = {};
        m_dev->GetDeviceCaps(&caps);
        m_maxStages = (std::min)((std::min)(caps.MaxTextureBlendStages, caps.MaxSimultaneousTextures), DWORD(8));
    }
    static const D3DTEXTURESTAGESTATETYPE kArgs[6] = {D3DTSS_COLORARG0, D3DTSS_COLORARG1, D3DTSS_COLORARG2,
                                                      D3DTSS_ALPHAARG0, D3DTSS_ALPHAARG1, D3DTSS_ALPHAARG2};
    DWORD stage = 0;
    for (DWORD op = 0; stage < m_maxStages; ++stage)
    {
        if (SUCCEEDED(m_dev->GetTextureStageState(stage, D3DTSS_COLOROP, &op)) && op == D3DTOP_DISABLE)
            break;
        for (D3DTEXTURESTAGESTATETYPE arg : kArgs)
        {
            DWORD v = 0;
            m_dev->GetTextureStageState(stage, arg, &v);
            if ((v & D3DTA_SELECTMASK) == D3DTA_TFACTOR)
                return false;
        }
    }
    if (stage >= m_maxStages)
        return false;

    s.stage = stage;
    for (int k = 0; k < 8; ++k)
        m_dev->GetTextureStageState(stage, kScaledStates[k], &s.states[k]);
    m_dev->GetTexture(stage, &s.texture);
    s.next = stage + 1 < 8;
    if (s.next)
    {
        m_dev->GetTextureStageState(stage + 1, D3DTSS_COLOROP, &s.nextColor);
        m_dev->GetTextureStageState(stage + 1, D3DTSS_ALPHAOP, &s.nextAlpha);
    }
    m_dev->GetRenderState(D3DRS_TEXTUREFACTOR, &s.factor);
    s.on = true;

    // As the roads (Shadows::DrawDecal): current x 2 x (factor / 2), so it can brighten too (up to 2). Alpha as it is.
    auto half = [](float v) { return static_cast<DWORD>((std::min)(255.0f, v * 127.5f + 0.5f)); };
    m_dev->SetRenderState(D3DRS_TEXTUREFACTOR, D3DCOLOR_ARGB(255, half(light[0]), half(light[1]), half(light[2])));
    m_dev->SetTexture(stage, nullptr);
    m_dev->SetTextureStageState(stage, D3DTSS_COLOROP, D3DTOP_MODULATE2X);
    m_dev->SetTextureStageState(stage, D3DTSS_COLORARG1, D3DTA_TFACTOR);
    m_dev->SetTextureStageState(stage, D3DTSS_COLORARG2, D3DTA_CURRENT);
    m_dev->SetTextureStageState(stage, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    m_dev->SetTextureStageState(stage, D3DTSS_ALPHAARG1, D3DTA_CURRENT);
    m_dev->SetTextureStageState(stage, D3DTSS_ALPHAARG2, D3DTA_CURRENT);
    m_dev->SetTextureStageState(stage, D3DTSS_RESULTARG, D3DTA_CURRENT);
    m_dev->SetTextureStageState(stage, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    if (s.next)
    {
        m_dev->SetTextureStageState(stage + 1, D3DTSS_COLOROP, D3DTOP_DISABLE);
        m_dev->SetTextureStageState(stage + 1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    }
    if (!logged)
    {
        logged = true;
        DWORD src = 0, dst = 0, lighting = 0;
        m_dev->GetRenderState(D3DRS_SRCBLEND, &src);
        m_dev->GetRenderState(D3DRS_DESTBLEND, &dst);
        m_dev->GetRenderState(D3DRS_LIGHTING, &lighting);
        Log::Write("lighting: first %s taking the light (blend %u/%u, lighting %u, texture stage %u): "
                   "x%.2f,%.2f,%.2f", what, src, dst, lighting, stage, light[0], light[1], light[2]);
    }
    return true;
}

void Lighting::EndScaled(ScaledStage& s)
{
    if (!s.on)
        return;
    s.on = false;
    for (int k = 0; k < 8; ++k)
        m_dev->SetTextureStageState(s.stage, kScaledStates[k], s.states[k]);
    m_dev->SetTexture(s.stage, s.texture);
    if (s.texture)
        s.texture->Release();
    s.texture = nullptr;
    if (s.next)
    {
        m_dev->SetTextureStageState(s.stage + 1, D3DTSS_COLOROP, s.nextColor);
        m_dev->SetTextureStageState(s.stage + 1, D3DTSS_ALPHAOP, s.nextAlpha);
    }
    m_dev->SetRenderState(D3DRS_TEXTUREFACTOR, s.factor);
}

void Lighting::Apply(const ShaderInfo* vs, const ShaderInfo* ps, int ffGroup)
{
    m_count = 0;
    m_lightCount = 0;
    if (!enabled && !hidePaintedTreeShadows)
        return;
    float dir[3];
    for (int k = 0; k < 2 && enabled; ++k)
    {
        const ShaderInfo* info = k == 0 ? vs : ps;
        if (!info || info->lightGroup < 0)
            continue;
        int g = info->lightGroup;
        if (SunSet(g))
            Set(k == 0, info->lightDiffuse, Sun(g));
        if (AmbientSet(g))
            Set(k == 0, info->lightAmbient, Ambient(g));
        if (Direction(g, dir))
            Set(k == 0, info->lightDir, dir);
    }
    const bool treeColours = enabled && (SunSet(kLightTree) || AmbientSet(kLightTree));
    const bool treeHillShadows = treeHills && ps && ps->codeHash == kTreePs;
    if (vs && vs->codeHash == kTreeVs && (treeColours || hidePaintedTreeShadows || treeHillShadows) &&
        EnsureTreeShader())
    {
        // Unset tree colours (or the lighting off) as BtS: no sun, full ambient (= colour 1).
        static const float kNoSun[3] = {0, 0, 0}, kFull[3] = {1, 1, 1}, kHide[3] = {1, 0, 0}, kShow[3] = {0, 0, 0};
        m_dev->GetVertexShader(&m_gameVs);
        m_dev->SetVertexShader(m_treeVs);
        if (!Direction(kLightTree, dir))
            dir[0] = dir[1] = 0, dir[2] = -1;
        Set(true, 100, dir);
        Set(true, 101, treeColours && SunSet(kLightTree) ? Sun(kLightTree) : kNoSun);
        Set(true, 102, treeColours && AmbientSet(kLightTree) ? Ambient(kLightTree) : kFull);
        Set(true, 103, hidePaintedTreeShadows ? kHide : kShow);
        Set(true, 104, treeHillSun);
        Set(true, 105, treeHillGrid);
        if (treeHillShadows && EnsureTreeHillsShader())
        {
            const float darkness[3] = {treeHillDarkness, 0, 0};
            Set(false, 0, darkness);
            m_dev->GetPixelShader(&m_gamePs);
            m_dev->SetPixelShader(m_treeHillsPs);
            m_dev->GetTexture(6, &m_gameTex6);
            m_dev->SetTexture(6, treeHills);
            for (int k = 0; k < 8; ++k)
            {
                m_dev->GetSamplerState(6, kHillSamplerStates[k], &m_gameSamp6[k]);
                m_dev->SetSamplerState(6, kHillSamplerStates[k], kHillSamplerValues[k]);
            }
        }
    }
    if (!enabled)
        return;
    if (!vs && ffGroup >= 0)
        ApplyFixedFunction(ffGroup);
}

void Lighting::ApplyFixedFunction(int g)
{
    DWORD lighting = FALSE;
    m_dev->GetRenderState(D3DRS_LIGHTING, &lighting);
    if (!lighting)
        return;
    const bool ground = GroundLit();
    if (ground)
        g = kLightBuilding;  // part of the land, so a unit's blob just drawn beside it doesn't change its light
    const bool colours = SunSet(g) || AmbientSet(g);
    float range = g == kLightBuilding ? g_config.buildingLightRange : 1.0f;
    bool headroom = ground && Headroom(2.0f, true);
    if (headroom)
        range = 2.0f;
    else
        headroom = range > 1.001f && Headroom(range, false);
    // A ship's unlit part (the sails): one more stage scales it by the change of light, until Restore. Through the
    // texture factor, or, where the draw uses that itself (TCiv4MechNonShader's team colour), through the lit colour.
    // With the Mech group's colours set (or cycling), it's lit as BtS's shader lights ships instead: a light of our
    // own with those colours, the stage multiplying by the lit colour, so its sails are as dark at night as theirs.
    if (g == kLightMech && UnlitShipPart())
    {
        if ((SunSet(g) || AmbientSet(g)) && BeginLitStage(nullptr, true))
            return;
        const float* light = DecalLight();
        if (light && !BeginScaled(light, m_shipPart, "unlit ship part (sails)", m_loggedShipPart))
            BeginLitStage(light);
        return;
    }
    // A ship or vehicle drawn with Civ4Mech.fx's TCiv4MechNonShader: lit, but its stages never read the lit colour
    // (texture, team colour and damage decal only), so no light reaches it. One more stage multiplies by it, as BtS's
    // shader version does (TCiv4MechShader: colour x (sun x N.L + ambient)).
    if (g == kLightMech)
        BeginLitStage(nullptr);
    if (g_config.emissiveFollowsLight)
        FollowEmissive();
    if (!colours && !headroom)
        return;
    const float scale = headroom ? 1.0f / range : 1.0f;
    float dir[3];
    const bool newDir = colours && Direction(g, dir);
    for (DWORD i : m_slots)
    {
        BOOL on = FALSE;
        D3DLIGHT9 l;
        if (m_lightCount == 8 || FAILED(m_dev->GetLightEnable(i, &on)) || !on || FAILED(m_dev->GetLight(i, &l)))
            continue;
        const bool directional = l.Type == D3DLIGHT_DIRECTIONAL;
        if (!directional && !headroom)
            continue;  // point lights (effects) keep their colours
        m_lights[m_lightCount++] = {i, l};
        // BtS puts each light's shade in the light itself (its global D3DRS_AMBIENT is white), so the INI colours
        // go there too: diffuse (and specular, which BtS keeps equal to it) = sun, the light's ambient = ambient.
        if (directional && SunSet(g))
        {
            l.Diffuse.r = l.Specular.r = Sun(g)[0];
            l.Diffuse.g = l.Specular.g = Sun(g)[1];
            l.Diffuse.b = l.Specular.b = Sun(g)[2];
        }
        if (directional && AmbientSet(g))
            l.Ambient.r = Ambient(g)[0], l.Ambient.g = Ambient(g)[1], l.Ambient.b = Ambient(g)[2];
        if (directional && newDir)
            l.Direction.x = dir[0], l.Direction.y = dir[1], l.Direction.z = dir[2];
        // Headroom: every light at 1 / range, but not the specular, which Direct3D adds after the texture stages.
        l.Diffuse.r *= scale, l.Diffuse.g *= scale, l.Diffuse.b *= scale;
        l.Ambient.r *= scale, l.Ambient.g *= scale, l.Ambient.b *= scale;
        m_dev->SetLight(i, &l);
    }
}

void Lighting::FollowEmissive()
{
    IDirect3DPixelShader9* ps = nullptr;
    m_dev->GetPixelShader(&ps);
    if (ps)
    {
        ps->Release();
        return;
    }
    D3DMATERIAL9 m = {};
    DWORD colorVertex = FALSE, diffuseSrc = D3DMCS_MATERIAL, ambientSrc = D3DMCS_MATERIAL,
          emissiveSrc = D3DMCS_MATERIAL, fvf = 0;
    m_dev->GetMaterial(&m);
    m_dev->GetRenderState(D3DRS_COLORVERTEX, &colorVertex);
    m_dev->GetRenderState(D3DRS_DIFFUSEMATERIALSOURCE, &diffuseSrc);
    m_dev->GetRenderState(D3DRS_AMBIENTMATERIALSOURCE, &ambientSrc);
    m_dev->GetRenderState(D3DRS_EMISSIVEMATERIALSOURCE, &emissiveSrc);
    m_dev->GetFVF(&fvf);
    auto fromVertex = [&](DWORD src) {
        return colorVertex && ((src == D3DMCS_COLOR1 && (!fvf || (fvf & D3DFVF_DIFFUSE))) ||
                               (src == D3DMCS_COLOR2 && (!fvf || (fvf & D3DFVF_SPECULAR))));
    };
    auto dark = [](const D3DCOLORVALUE& c) { return c.r < 0.5f / 255 && c.g < 0.5f / 255 && c.b < 0.5f / 255; };
    // A glow from the vertices can't be scaled; one with nothing for the lights to light (an effect) stays a glow.
    if (fromVertex(emissiveSrc) || dark(m.Emissive) ||
        (!fromVertex(diffuseSrc) && !fromVertex(ambientSrc) && dark(m.Diffuse) && dark(m.Ambient)))
        return;
    // ...and only under the land's light (a directional light on); unlit parts (ships' sails) are UnlitShipPart's.
    bool sunlit = false;
    for (DWORD i : m_slots)
    {
        BOOL on = FALSE;
        D3DLIGHT9 l;
        if (SUCCEEDED(m_dev->GetLightEnable(i, &on)) && on && SUCCEEDED(m_dev->GetLight(i, &l)) &&
            l.Type == D3DLIGHT_DIRECTIONAL)
        {
            sunlit = true;
            break;
        }
    }
    const float* light = sunlit ? DecalLight() : nullptr;
    if (!light)
        return;
    // Headroom keeps the game's material itself (RestoreHeadroom); otherwise it's kept here for Restore.
    if (!m_headroom.on)
    {
        m_emissiveMaterial = m;
        m_emissiveOn = true;
    }
    m.Emissive.r *= light[0], m.Emissive.g *= light[1], m.Emissive.b *= light[2];
    m_dev->SetMaterial(&m);
    if (!m_loggedEmissive)
    {
        m_loggedEmissive = true;
        Log::Write("lighting: first glowing model's emissive colour follows the light ([lighting] "
                   "EmissiveFollowsLight; now x %.2f,%.2f,%.2f)", light[0], light[1], light[2]);
    }
}

bool Lighting::BeginLitStage(const float* light, bool ownLight)
{
    LitStage& s = m_litStage;
    s.on = false;
    IDirect3DPixelShader9* ps = nullptr;
    m_dev->GetPixelShader(&ps);
    if (ps)
    {
        ps->Release();
        return false;
    }
    // Not additive (a glow).
    DWORD blend = FALSE, dst = D3DBLEND_ZERO;
    m_dev->GetRenderState(D3DRS_ALPHABLENDENABLE, &blend);
    m_dev->GetRenderState(D3DRS_DESTBLEND, &dst);
    if (blend && dst == D3DBLEND_ONE)
        return false;
    if (!light && !ownLight)
    {
        // Under a directional light, which the stages don't read.
        bool sunlit = false;
        for (DWORD i : m_slots)
        {
            BOOL on = FALSE;
            D3DLIGHT9 l;
            if (SUCCEEDED(m_dev->GetLightEnable(i, &on)) && on && SUCCEEDED(m_dev->GetLight(i, &l)) &&
                l.Type == D3DLIGHT_DIRECTIONAL)
            {
                sunlit = true;
                break;
            }
        }
        if (!sunlit)
            return false;
    }
    if (!m_maxStages)
    {
        D3DCAPS9 caps = {};
        m_dev->GetDeviceCaps(&caps);
        m_maxStages = (std::min)((std::min)(caps.MaxTextureBlendStages, caps.MaxSimultaneousTextures), DWORD(8));
    }
    static const D3DTEXTURESTAGESTATETYPE kArgs[3] = {D3DTSS_COLORARG0, D3DTSS_COLORARG1, D3DTSS_COLORARG2};
    DWORD stage = 0;
    for (DWORD op = D3DTOP_DISABLE; stage < m_maxStages; ++stage)
    {
        if (FAILED(m_dev->GetTextureStageState(stage, D3DTSS_COLOROP, &op)) || op == D3DTOP_DISABLE)
            break;
        // A stage reading the lit colour (DIFFUSE, or CURRENT in the first stage): lit already. Only the arguments its
        // operation uses count: COLORARG0 and COLORARG2 default to CURRENT, so a stage 0 of SELECTARG1 texture, or of
        // any operation but MULTIPLYADD and LERP, would otherwise look lit.
        DWORD a[3] = {};
        for (int k = 0; k < 3; ++k)
            m_dev->GetTextureStageState(stage, kArgs[k], &a[k]);
        auto lit = [&](DWORD v) {
            const DWORD sel = v & D3DTA_SELECTMASK;
            return sel == D3DTA_DIFFUSE || (stage == 0 && sel == D3DTA_CURRENT);
        };
        if (((op == D3DTOP_MULTIPLYADD || op == D3DTOP_LERP) && lit(a[0])) ||
            (op != D3DTOP_SELECTARG2 && lit(a[1])) || (op != D3DTOP_SELECTARG1 && lit(a[2])))
            return false;
        DWORD result = D3DTA_CURRENT;
        m_dev->GetTextureStageState(stage, D3DTSS_RESULTARG, &result);
        if (result != D3DTA_CURRENT)
            return false;
    }
    if (stage == 0 || stage >= m_maxStages)
        return false;

    s.stage = stage;
    for (int k = 0; k < 8; ++k)
        m_dev->GetTextureStageState(stage, kScaledStates[k], &s.states[k]);
    m_dev->GetTexture(stage, &s.texture);
    s.next = stage + 1 < 8;
    if (s.next)
    {
        m_dev->GetTextureStageState(stage + 1, D3DTSS_COLOROP, &s.nextColor);
        m_dev->GetTextureStageState(stage + 1, D3DTSS_ALPHAOP, &s.nextAlpha);
    }
    s.material = light != nullptr;
    s.ownLight = ownLight && !s.material;
    if (s.ownLight)
    {
        // The Mech group's sun and ambient, from the Mech direction (else the shadows' sun), as BtS's shader lights
        // ships. Normals renormalised: ships are drawn scaled down, which would shorten them and dim the light.
        D3DLIGHT9 l = {};
        l.Type = D3DLIGHT_DIRECTIONAL;
        const int g = kLightMech;
        if (SunSet(g))
            l.Diffuse.r = Sun(g)[0], l.Diffuse.g = Sun(g)[1], l.Diffuse.b = Sun(g)[2];
        if (AmbientSet(g))
            l.Ambient.r = Ambient(g)[0], l.Ambient.g = Ambient(g)[1], l.Ambient.b = Ambient(g)[2];
        float dir[3];
        if (!Direction(g, dir))
        {
            const float* sun = SunDirection();
            const float len = std::sqrt(sun[0] * sun[0] + sun[1] * sun[1] + sun[2] * sun[2]);
            for (int i = 0; i < 3; ++i)
                dir[i] = sun[i] / (len > 0 ? len : 1);
        }
        l.Direction.x = dir[0], l.Direction.y = dir[1], l.Direction.z = dir[2];
        s.hadLight = SUCCEEDED(m_dev->GetLight(kOwnLight, &s.oldLight));
        s.oldEnable = FALSE;
        m_dev->GetLightEnable(kOwnLight, &s.oldEnable);
        m_dev->GetRenderState(D3DRS_NORMALIZENORMALS, &s.normalize);
        m_dev->SetLight(kOwnLight, &l);
        m_dev->LightEnable(kOwnLight, TRUE);
        m_dev->SetRenderState(D3DRS_NORMALIZENORMALS, TRUE);
    }
    if (s.material)
    {
        // No light on: the lit colour is the material's emissive (plus D3DRS_AMBIENT x its ambient, here none), so the
        // change of light goes there at half strength, doubled by the stage (it can brighten too, up to 2).
        m_dev->GetMaterial(&s.saved);
        m_dev->GetRenderState(D3DRS_COLORVERTEX, &s.colorVertex);
        D3DMATERIAL9 m = s.saved;
        m.Emissive.r = (std::min)(1.0f, light[0] * 0.5f);
        m.Emissive.g = (std::min)(1.0f, light[1] * 0.5f);
        m.Emissive.b = (std::min)(1.0f, light[2] * 0.5f);
        m.Ambient.r = m.Ambient.g = m.Ambient.b = 0;
        m_dev->SetMaterial(&m);
        m_dev->SetRenderState(D3DRS_COLORVERTEX, FALSE);
    }
    s.on = true;
    m_dev->SetTexture(stage, nullptr);
    m_dev->SetTextureStageState(stage, D3DTSS_COLOROP, s.material ? D3DTOP_MODULATE2X : D3DTOP_MODULATE);
    m_dev->SetTextureStageState(stage, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
    m_dev->SetTextureStageState(stage, D3DTSS_COLORARG2, D3DTA_CURRENT);
    m_dev->SetTextureStageState(stage, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    m_dev->SetTextureStageState(stage, D3DTSS_ALPHAARG1, D3DTA_CURRENT);
    m_dev->SetTextureStageState(stage, D3DTSS_ALPHAARG2, D3DTA_CURRENT);
    m_dev->SetTextureStageState(stage, D3DTSS_RESULTARG, D3DTA_CURRENT);
    m_dev->SetTextureStageState(stage, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    if (s.next)
    {
        m_dev->SetTextureStageState(stage + 1, D3DTSS_COLOROP, D3DTOP_DISABLE);
        m_dev->SetTextureStageState(stage + 1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    }
    bool& logged = s.ownLight ? m_loggedOwnLight : s.material ? m_loggedLitSail : m_loggedLitMech;
    if (!logged)
    {
        logged = true;
        if (s.ownLight)
            Log::Write("lighting: first unlit ship part (sails) lit by the Mech colours as BtS's shader lights ships "
                       "(a light of our own, texture stage %u)", stage);
        else if (s.material)
            Log::Write("lighting: first unlit ship part using the texture factor itself (sails, TCiv4MechNonShader) "
                       "taking the light through its material (texture stage %u): x%.2f,%.2f,%.2f", stage, light[0],
                       light[1], light[2]);
        else
            Log::Write("lighting: first ship or vehicle whose stages ignore the light (TCiv4MechNonShader) lit through "
                       "one more texture stage (%u)", stage);
    }
    return true;
}

void Lighting::EndLitStage()
{
    LitStage& s = m_litStage;
    if (!s.on)
        return;
    s.on = false;
    for (int k = 0; k < 8; ++k)
        m_dev->SetTextureStageState(s.stage, kScaledStates[k], s.states[k]);
    m_dev->SetTexture(s.stage, s.texture);
    if (s.texture)
        s.texture->Release();
    s.texture = nullptr;
    if (s.next)
    {
        m_dev->SetTextureStageState(s.stage + 1, D3DTSS_COLOROP, s.nextColor);
        m_dev->SetTextureStageState(s.stage + 1, D3DTSS_ALPHAOP, s.nextAlpha);
    }
    if (s.material)
    {
        m_dev->SetMaterial(&s.saved);
        m_dev->SetRenderState(D3DRS_COLORVERTEX, s.colorVertex);
    }
    if (s.ownLight)
    {
        m_dev->LightEnable(kOwnLight, s.oldEnable);
        if (s.hadLight)
            m_dev->SetLight(kOwnLight, &s.oldLight);
        m_dev->SetRenderState(D3DRS_NORMALIZENORMALS, s.normalize);
    }
}

bool Lighting::GameLight(float* colours)
{
    DWORD lighting = FALSE;
    m_dev->GetRenderState(D3DRS_LIGHTING, &lighting);
    if (!lighting)
        return false;
    for (DWORD i : m_slots)
    {
        BOOL on = FALSE;
        D3DLIGHT9 l;
        if (FAILED(m_dev->GetLightEnable(i, &on)) || !on || FAILED(m_dev->GetLight(i, &l)) ||
            l.Type != D3DLIGHT_DIRECTIONAL)
            continue;
        const float rgb[6] = {l.Diffuse.r, l.Diffuse.g, l.Diffuse.b, l.Ambient.r, l.Ambient.g, l.Ambient.b};
        memcpy(colours, rgb, sizeof(rgb));
        return true;
    }
    return false;
}

bool Lighting::GroundLit()
{
    if (g_config.groundLitTextures.empty())
        return false;
    IDirect3DBaseTexture9* base = nullptr;
    if (FAILED(m_dev->GetTexture(0, &base)) || !base)
        return false;
    const bool listed = m_groundLitTextures.Contains(base);
    base->Release();
    return listed;
}

bool Lighting::Headroom(float range, bool ground)
{
    IDirect3DPixelShader9* ps = nullptr;
    m_dev->GetPixelShader(&ps);
    if (ps)
    {
        ps->Release();
        return false;
    }
    D3DMATERIAL9 m = {};
    DWORD colorVertex = FALSE, diffuseSrc = D3DMCS_MATERIAL, ambientSrc = D3DMCS_MATERIAL,
          emissiveSrc = D3DMCS_MATERIAL, fvf = 0;
    m_dev->GetMaterial(&m);
    m_dev->GetRenderState(D3DRS_COLORVERTEX, &colorVertex);
    m_dev->GetRenderState(D3DRS_DIFFUSEMATERIALSOURCE, &diffuseSrc);
    m_dev->GetRenderState(D3DRS_AMBIENTMATERIALSOURCE, &ambientSrc);
    m_dev->GetRenderState(D3DRS_EMISSIVEMATERIALSOURCE, &emissiveSrc);
    m_dev->GetFVF(&fvf);
    auto fromVertex = [&](DWORD src) {
        return colorVertex && ((src == D3DMCS_COLOR1 && (!fvf || (fvf & D3DFVF_DIFFUSE))) ||
                               (src == D3DMCS_COLOR2 && (!fvf || (fvf & D3DFVF_SPECULAR))));
    };
    auto dark = [](const D3DCOLORVALUE& c) { return c.r < 0.5f / 255 && c.g < 0.5f / 255 && c.b < 0.5f / 255; };
    if (fromVertex(emissiveSrc) ||
        (!fromVertex(diffuseSrc) && !fromVertex(ambientSrc) && dark(m.Diffuse) && dark(m.Ambient)))
        return false;

    // The draw's own stages: one of them reads the lit colour (else the lights don't show, and the texture would
    // just be brightened), none the texture factor, all into the current colour. Ours goes after them.
    if (!m_maxStages)
    {
        D3DCAPS9 caps = {};
        m_dev->GetDeviceCaps(&caps);
        m_maxStages = (std::min)((std::min)(caps.MaxTextureBlendStages, caps.MaxSimultaneousTextures), DWORD(8));
    }
    static const D3DTEXTURESTAGESTATETYPE kAlphaArgs[3] = {D3DTSS_ALPHAARG0, D3DTSS_ALPHAARG1, D3DTSS_ALPHAARG2};
    bool readsLit = false;
    DWORD stage = 0;
    for (; stage < m_maxStages; ++stage)
    {
        DWORD op = D3DTOP_DISABLE, a0 = 0, a1 = 0, a2 = 0, result = D3DTA_CURRENT;
        if (FAILED(m_dev->GetTextureStageState(stage, D3DTSS_COLOROP, &op)) || op == D3DTOP_DISABLE)
            break;
        m_dev->GetTextureStageState(stage, D3DTSS_COLORARG0, &a0);
        m_dev->GetTextureStageState(stage, D3DTSS_COLORARG1, &a1);
        m_dev->GetTextureStageState(stage, D3DTSS_COLORARG2, &a2);
        m_dev->GetTextureStageState(stage, D3DTSS_RESULTARG, &result);
        if (result != D3DTA_CURRENT)
            return false;
        for (DWORD a : {a0, a1, a2})
            if ((a & D3DTA_SELECTMASK) == D3DTA_TFACTOR)
                return false;
        for (D3DTEXTURESTAGESTATETYPE s : kAlphaArgs)
        {
            DWORD a = 0;
            m_dev->GetTextureStageState(stage, s, &a);
            if ((a & D3DTA_SELECTMASK) == D3DTA_TFACTOR)
                return false;
        }
        // The lit colour: DIFFUSE, or CURRENT in the first stage. Its complement would come out wrong.
        auto lit = [&](DWORD a) {
            const DWORD sel = a & D3DTA_SELECTMASK;
            return sel == D3DTA_DIFFUSE || (stage == 0 && sel == D3DTA_CURRENT);
        };
        const bool r0 = (op == D3DTOP_MULTIPLYADD || op == D3DTOP_LERP) && lit(a0);
        const bool r1 = op != D3DTOP_SELECTARG2 && lit(a1);
        const bool r2 = op != D3DTOP_SELECTARG1 && lit(a2);
        if ((r0 && (a0 & D3DTA_COMPLEMENT)) || (r1 && (a1 & D3DTA_COMPLEMENT)) || (r2 && (a2 & D3DTA_COMPLEMENT)))
            return false;
        readsLit = readsLit || r0 || r1 || r2;
    }
    if (ground)
    {
        DWORD op = 0, a1 = 0, a2 = 0;
        m_dev->GetTextureStageState(0, D3DTSS_COLOROP, &op);
        m_dev->GetTextureStageState(0, D3DTSS_COLORARG1, &a1);
        m_dev->GetTextureStageState(0, D3DTSS_COLORARG2, &a2);
        const bool plain = op == D3DTOP_MODULATE && ((a1 == D3DTA_TEXTURE && a2 == D3DTA_DIFFUSE) ||
                                                     (a1 == D3DTA_DIFFUSE && a2 == D3DTA_TEXTURE));
        if (!plain)
            return false;
        stage = 0;
    }
    else if (!readsLit || stage >= m_maxStages)
        return false;

    SavedHeadroom& h = m_headroom;
    static const D3DTEXTURESTAGESTATETYPE kStates[8] = {D3DTSS_COLOROP,   D3DTSS_COLORARG1, D3DTSS_COLORARG2,
                                                        D3DTSS_ALPHAOP,   D3DTSS_ALPHAARG1, D3DTSS_ALPHAARG2,
                                                        D3DTSS_RESULTARG, D3DTSS_TEXTURETRANSFORMFLAGS};
    h.stage = stage;
    for (int k = 0; k < 8; ++k)
        m_dev->GetTextureStageState(stage, kStates[k], &h.states[k]);
    h.texture = nullptr;
    m_dev->GetTexture(stage, &h.texture);
    h.nextColor = h.nextAlpha = D3DTOP_DISABLE;
    if (stage + 1 < 8)
    {
        m_dev->GetTextureStageState(stage + 1, D3DTSS_COLOROP, &h.nextColor);
        m_dev->GetTextureStageState(stage + 1, D3DTSS_ALPHAOP, &h.nextAlpha);
    }
    m_dev->GetRenderState(D3DRS_TEXTUREFACTOR, &h.factor);
    m_dev->GetRenderState(D3DRS_AMBIENT, &h.ambient);
    h.material = m;
    h.on = true;

    if (ground)
        m_dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_ADDSIGNED);
    else
    {
        // current x 2 x (range / 2). Alpha as it is.
        const DWORD f = static_cast<DWORD>((std::min)(255.0f, range * 127.5f + 0.5f));
        m_dev->SetRenderState(D3DRS_TEXTUREFACTOR, D3DCOLOR_ARGB(255, f, f, f));
        m_dev->SetTexture(stage, nullptr);
        m_dev->SetTextureStageState(stage, D3DTSS_COLOROP, D3DTOP_MODULATE2X);
        m_dev->SetTextureStageState(stage, D3DTSS_COLORARG1, D3DTA_TFACTOR);
        m_dev->SetTextureStageState(stage, D3DTSS_COLORARG2, D3DTA_CURRENT);
        m_dev->SetTextureStageState(stage, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
        m_dev->SetTextureStageState(stage, D3DTSS_ALPHAARG1, D3DTA_CURRENT);
        m_dev->SetTextureStageState(stage, D3DTSS_ALPHAARG2, D3DTA_CURRENT);
        m_dev->SetTextureStageState(stage, D3DTSS_RESULTARG, D3DTA_CURRENT);
        m_dev->SetTextureStageState(stage, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
        if (stage + 1 < 8)
        {
            m_dev->SetTextureStageState(stage + 1, D3DTSS_COLOROP, D3DTOP_DISABLE);
            m_dev->SetTextureStageState(stage + 1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
        }
    }
    // The rest of the light Direct3D adds before the stages: the material's emissive and the global ambient.
    const float scale = 1.0f / range;
    D3DMATERIAL9 scaled = m;
    scaled.Emissive.r *= scale, scaled.Emissive.g *= scale, scaled.Emissive.b *= scale;
    m_dev->SetMaterial(&scaled);
    auto channel = [&](int shift) {
        return static_cast<DWORD>(((h.ambient >> shift) & 0xFF) * scale + 0.5f) << shift;
    };
    m_dev->SetRenderState(D3DRS_AMBIENT, (h.ambient & 0xFF000000) | channel(16) | channel(8) | channel(0));
    if (ground && !m_loggedGroundLit)
    {
        m_loggedGroundLit = true;
        Log::Write("lighting: first model lit as the ground is ([lighting] GroundLitTextures)");
    }
    if (!ground && !m_loggedHeadroom)
    {
        m_loggedHeadroom = true;
        Log::Write("lighting: first building lit with BuildingLightRange %.2f (texture stage %u)", range, stage);
    }
    return true;
}

void Lighting::RestoreHeadroom()
{
    SavedHeadroom& h = m_headroom;
    if (!h.on)
        return;
    h.on = false;
    static const D3DTEXTURESTAGESTATETYPE kStates[8] = {D3DTSS_COLOROP,   D3DTSS_COLORARG1, D3DTSS_COLORARG2,
                                                        D3DTSS_ALPHAOP,   D3DTSS_ALPHAARG1, D3DTSS_ALPHAARG2,
                                                        D3DTSS_RESULTARG, D3DTSS_TEXTURETRANSFORMFLAGS};
    for (int k = 0; k < 8; ++k)
        m_dev->SetTextureStageState(h.stage, kStates[k], h.states[k]);
    m_dev->SetTexture(h.stage, h.texture);
    if (h.texture)
        h.texture->Release();
    h.texture = nullptr;
    if (h.stage + 1 < 8)
    {
        m_dev->SetTextureStageState(h.stage + 1, D3DTSS_COLOROP, h.nextColor);
        m_dev->SetTextureStageState(h.stage + 1, D3DTSS_ALPHAOP, h.nextAlpha);
    }
    m_dev->SetRenderState(D3DRS_TEXTUREFACTOR, h.factor);
    m_dev->SetRenderState(D3DRS_AMBIENT, h.ambient);
    m_dev->SetMaterial(&h.material);
}

void Lighting::Restore()
{
    EndScaled(m_shipPart);
    EndLitStage();
    for (int i = m_count - 1; i >= 0; --i)
    {
        const Saved& s = m_saved[i];
        if (s.vs)
            m_dev->SetVertexShaderConstantF(s.reg, s.value, 1);
        else
            m_dev->SetPixelShaderConstantF(s.reg, s.value, 1);
    }
    m_count = 0;
    if (m_gamePs)
    {
        m_dev->SetPixelShader(m_gamePs);
        m_gamePs->Release();
        m_gamePs = nullptr;
        m_dev->SetTexture(6, m_gameTex6);
        if (m_gameTex6)
            m_gameTex6->Release();
        m_gameTex6 = nullptr;
        for (int k = 0; k < 8; ++k)
            m_dev->SetSamplerState(6, kHillSamplerStates[k], m_gameSamp6[k]);
    }
    if (m_gameVs)
    {
        m_dev->SetVertexShader(m_gameVs);
        m_gameVs->Release();
        m_gameVs = nullptr;
    }
    for (int i = m_lightCount - 1; i >= 0; --i)
        m_dev->SetLight(m_lights[i].index, &m_lights[i].light);
    m_lightCount = 0;
    if (m_emissiveOn)
    {
        m_emissiveOn = false;
        m_dev->SetMaterial(&m_emissiveMaterial);
    }
    RestoreHeadroom();
}

void Lighting::TerrainConstants(float* out, float normalSpacing, UINT normalCells, bool fromNormals) const
{
    // The light's part: once per frame (and again if the lighting was switched on or off since).
    if (m_terrainFrame != m_frame || m_terrainEnabled != enabled)
    {
        m_terrainFrame = m_frame;
        m_terrainEnabled = enabled;
        TerrainLight();
    }
    memcpy(out, m_terrainBase, sizeof(m_terrainBase));
    // The draw's part: per-pixel lighting where the sun has turned from the baked one (or TerrainShading shades from
    // the normals) and a normal map is given.
    const bool perPixel = (m_terrainTurned || fromNormals) && normalSpacing > 0 && normalCells > 0;
    if (perPixel)
    {
        out[28] = 1.0f / (normalSpacing * normalCells);
        out[29] = 0.5f / normalCells;
        out[30] = 1.0f;
    }
    out[16] = enabled && (!m_terrainSame || perPixel) ? 1.0f : 0.0f;
}

void Lighting::TerrainLight() const
{
    float* c = m_terrainBase;
    memset(c, 0, 32 * sizeof(float));
    const float* bakedAmbient = g_config.bakedTerrainAmbient;
    const float* bakedSun = g_config.bakedTerrainSun;
    for (int i = 0; i < 3; ++i)
    {
        c[0 + i] = bakedAmbient[i];
        c[4 + i] = bakedSun[i] > 0.001f ? 1.0f / bakedSun[i] : 0.0f;
        c[8 + i] = AmbientSet(kLightTerrain) ? Ambient(kLightTerrain)[i] : bakedAmbient[i];
        c[12 + i] = SunSet(kLightTerrain) ? Sun(kLightTerrain)[i] : bakedSun[i];
    }
    // Directions: towards the sun (the negated travel direction), unit length. The terrain's new sun: LightDirection,
    // else the shadows' SunDirection (MatchShadowDirection=1), else the baked one.
    auto towards = [](const float* travel, float* out) {
        float len = std::sqrt(travel[0] * travel[0] + travel[1] * travel[1] + travel[2] * travel[2]);
        for (int i = 0; i < 3; ++i)
            out[i] = -travel[i] / (len > 0 ? len : 1);
    };
    const float* newDir = g_config.haveLightDirection ? g_config.lightDirection
                          : g_config.matchShadowDirection ? SunDirection()
                                                          : g_config.bakedTerrainDirection;
    towards(newDir, c + 20);
    towards(g_config.bakedTerrainDirection, c + 24);
    m_terrainTurned = false;
    for (int i = 0; i < 3; ++i)
        m_terrainTurned = m_terrainTurned || std::fabs(c[20 + i] - c[24 + i]) > 1e-4f;
    // Colours equal to the baked ones and the sun where BtS baked it: exactly as baked.
    m_terrainSame = true;
    for (int i = 0; i < 3; ++i)
        m_terrainSame = m_terrainSame && std::fabs(c[8 + i] - bakedAmbient[i]) < 0.5f / 255 &&
                        std::fabs(c[12 + i] - bakedSun[i]) < 0.5f / 255;
}

void Lighting::CheckLightmap(IDirect3DBaseTexture9* base)
{
    if (!base || !m_checked.insert(base).second || base->GetType() != D3DRTYPE_TEXTURE)
        return;
    auto* tex = static_cast<IDirect3DTexture9*>(base);
    D3DSURFACE_DESC d = {};
    D3DLOCKED_RECT lr;
    if (FAILED(tex->GetLevelDesc(0, &d)) || (d.Format != D3DFMT_A8R8G8B8 && d.Format != D3DFMT_X8R8G8B8) ||
        d.Pool == D3DPOOL_DEFAULT || FAILED(tex->LockRect(0, &lr, nullptr, D3DLOCK_READONLY)))
    {
        Log::Write("lighting: lightmap %ux%u format %u can't be read; not checked", d.Width, d.Height, d.Format);
        return;
    }
    // Undo the half-strength storage, remove the baked ambient, divide by the baked sun: if the bake is
    // (ambient + sun x amount) / 2, the three channels then agree. Their spread (max - min) per texel says how well
    // the re-light can recover the amount.
    std::vector<float> spread;
    float lo = 1e9f, hi = -1e9f;
    unsigned saturated = 0, total = 0;
    for (UINT y = 0; y < d.Height; y += 4)
    {
        const DWORD* row = reinterpret_cast<const DWORD*>(static_cast<const BYTE*>(lr.pBits) + y * lr.Pitch);
        for (UINT x = 0; x < d.Width; x += 4)
        {
            DWORD p = row[x];
            float c[3] = {((p >> 16) & 0xFF) / 255.0f, ((p >> 8) & 0xFF) / 255.0f, (p & 0xFF) / 255.0f};
            float k[3];
            for (int i = 0; i < 3; ++i)
                k[i] = (2 * c[i] - g_config.bakedTerrainAmbient[i]) /
                       (g_config.bakedTerrainSun[i] > 0.001f ? g_config.bakedTerrainSun[i] : 1.0f);
            ++total;
            if (((p >> 16) & 0xFF) == 255 || ((p >> 8) & 0xFF) == 255 || (p & 0xFF) == 255)
            {
                ++saturated;
                continue;
            }
            float mn = (std::min)({k[0], k[1], k[2]}), mx = (std::max)({k[0], k[1], k[2]});
            spread.push_back(mx - mn);
            lo = (std::min)(lo, mn);
            hi = (std::max)(hi, mx);
        }
    }
    tex->UnlockRect(0);
    if (spread.empty())
    {
        Log::Write("lighting: lightmap %ux%u: every sampled texel saturated", d.Width, d.Height);
        return;
    }
    std::sort(spread.begin(), spread.end());
    Log::Write("lighting: lightmap %ux%u check (%u texels sampled, %u saturated): amount of sun %.3f..%.3f; channel "
               "spread median %.3f, 95%% %.3f, max %.3f (near 0 = the re-light is exact)",
               d.Width, d.Height, total, saturated, lo, hi, spread[spread.size() / 2], spread[spread.size() * 95 / 100],
               spread.back());
}
