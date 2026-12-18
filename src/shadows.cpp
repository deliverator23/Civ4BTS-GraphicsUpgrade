#include "shadows.h"
#include "camera.h"
#include "detail_normals.h"
#include "matrix.h"
#include "overlay.h"
#include "plot_stamps.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#include "river_flood_ps.h"
#include "river_flood_vs.h"
#include "river_flow.h"
#include "terrain_sm3_ps.h"
#include "terrain_sm3_vs.h"
#include "river_ps.h"
#include "river_vs.h"
#include "shadow_blur_ps.h"
#include "sun_depth_ps.h"
#include "sun_depth_vs.h"
#include "water_shadow_ps.h"
#include "water_shadow_vs.h"
#include "terrain_shadow_ps.h"
#include "terrain_shadow_vs.h"

namespace
{
const float kDepthRange = 4000.0f;  // sun camera depth half-range, world units
// How far behind the terrain's surface (along the sun) a caster's part may be and still cast: trunks and feet standing
// on it, on slopes too. Anything further behind (a forest beyond a peak) is hidden from the sun by the terrain.
const float kSunDepthBias = 8.0f;
// Buildings, improvements and features (BuildingPart) get only this much: BtS sets many of them well into the ground
// (a sunken ice sheet, a rock arch, a building's foundations on a slope), and their buried parts would otherwise cast
// a band on the ground's sunward side, just in front of them. Units and trees are pulled the difference towards the
// sun on their redraws (D3DRS_DEPTHBIAS), so for them it comes to kSunDepthBias as before.
const float kStaticSunDepthBias = 0.5f;
// BtS's River.fx River_Shader passes (floodplain P0, river P1), by shader hash: our copies assume their exact code,
// including a light-vector register that isn't in their constant tables (see river_shadow.hlsl).
// (Instruction-only fingerprints, ShaderInfo::codeHash: the same in Steam's and older builds of BtS.)
const uint64_t kRiverFloodVs = 0x9caa1986734d37b6ull, kRiverFloodPs = 0x0c6eae0ce4d270c9ull;
const uint64_t kRiverVs = 0xface9d16cea625ceull, kRiverPs = 0xcda08ea717944639ull;
// On a river normal map, whether it has ripples (a DWORD, Shadows::RiverRipples): {6F1B7C52-3E0A-4D0B-9A55-52D1C8E7A314}
const GUID kRipplesData = {0x6f1b7c52, 0x3e0a, 0x4d0b, {0x9a, 0x55, 0x52, 0xd1, 0xc8, 0xe7, 0xa3, 0x14}};
// Ripples: the normals' red or green varying by at least this much (standard deviation, of 255) over the channels.
// BtS's map 0.8; GraphicsUpgrade\Assets' rippled one 11 to 14.
const double kRipplesLeast = 4;
// Shadow texture outside the shadowed area: light factor 1 (colour), coverage 0 (alpha).
const D3DCOLOR kNoShadow = 0x00FFFFFF;

std::vector<DWORD> Tokens(const BYTE* bytes, size_t size)
{
    std::vector<DWORD> v(size / 4);
    memcpy(v.data(), bytes, size);
    return v;
}

void Normalize(float* v)
{
    float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (l > 0)
        for (int i = 0; i < 3; ++i)
            v[i] /= l;
}

float Dot(const float* a, const float* b)
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

// 4x4 from three register rows (a world matrix) plus (0, 0, 0, 1).
void WorldFromRows(const float* rows, float* w)
{
    memcpy(w, rows, 12 * sizeof(float));
    w[12] = w[13] = w[14] = 0;
    w[15] = 1;
}

const D3DRENDERSTATETYPE kCasterStates[] = {
    D3DRS_ZENABLE,         D3DRS_ZWRITEENABLE,    D3DRS_ZFUNC,            D3DRS_CULLMODE,         D3DRS_ALPHABLENDENABLE,
    D3DRS_SRCBLEND,        D3DRS_DESTBLEND,       D3DRS_BLENDOP,          D3DRS_COLORWRITEENABLE,
    D3DRS_FOGENABLE,       D3DRS_CLIPPLANEENABLE, D3DRS_SRGBWRITEENABLE,  D3DRS_SEPARATEALPHABLENDENABLE,
    D3DRS_STENCILENABLE,   D3DRS_SCISSORTESTENABLE, D3DRS_MULTISAMPLEANTIALIAS, D3DRS_MULTISAMPLEMASK,
    D3DRS_DEPTHBIAS,       D3DRS_SLOPESCALEDEPTHBIAS};
}

Shadows::Shadows(IDirect3DDevice9* device) : m_dev(device)
{
    m_blobTextures.Load(g_config.blobShadowTexture, "[shadows] BlobShadowTexture");
    m_noShadowTextures.Load(g_config.noShadowTextures, "[shadows] NoShadowTextures");
    m_surfaceTextures.Load(g_config.waterSurfaceTextures, "[water] SurfaceTextures");
}

bool Shadows::EnsureShaders()
{
    if (m_terrainVs && m_terrainPs && m_blurPs && m_riverFloodVs && m_riverFloodPs && m_riverVs && m_riverPs &&
        m_waterVs && m_waterPs)
        return true;
    ULONG before = DeviceRefs(m_dev);
    auto vs = [&](const BYTE* code, size_t size, IDirect3DVertexShader9** out) {
        return *out || SUCCEEDED(m_dev->CreateVertexShader(Tokens(code, size).data(), out));
    };
    auto ps = [&](const BYTE* code, size_t size, IDirect3DPixelShader9** out) {
        return *out || SUCCEEDED(m_dev->CreatePixelShader(Tokens(code, size).data(), out));
    };
    bool ok = vs(g_terrainShadowVS, sizeof(g_terrainShadowVS), &m_terrainVs) &&
              ps(g_terrainShadowPS, sizeof(g_terrainShadowPS), &m_terrainPs) &&
              ps(g_shadowBlurPS, sizeof(g_shadowBlurPS), &m_blurPs) &&
              vs(g_riverFloodVS, sizeof(g_riverFloodVS), &m_riverFloodVs) &&
              ps(g_riverFloodPS, sizeof(g_riverFloodPS), &m_riverFloodPs) && vs(g_riverVS, sizeof(g_riverVS), &m_riverVs) &&
              ps(g_riverPS, sizeof(g_riverPS), &m_riverPs) &&
              vs(g_waterShadowVS, sizeof(g_waterShadowVS), &m_waterVs) &&
              ps(g_waterShadowPS, sizeof(g_waterShadowPS), &m_waterPs);
    m_internalRefs += DeviceRefs(m_dev) - before;
    if (!ok)
    {
        Log::Write("shadows: creating our shaders failed; shadows off");
        enabled = false;
    }
    return ok;
}

bool Shadows::EnsureResources()
{
    if (m_cast && m_lit)
        return true;
    ULONG before = DeviceRefs(m_dev);
    UINT size = g_config.shadowSize;
    bool ok = SUCCEEDED(m_dev->CreateTexture(size, size, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT,
                                             &m_cast, nullptr)) &&
              SUCCEEDED(m_cast->GetSurfaceLevel(0, &m_castSurf)) &&
              SUCCEEDED(m_dev->CreateTexture(size, size, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT,
                                             &m_lit, nullptr)) &&
              SUCCEEDED(m_lit->GetSurfaceLevel(0, &m_litSurf));
    m_internalRefs += DeviceRefs(m_dev) - before;
    if (!ok)
    {
        Log::Write("shadows: creating the %ux%u shadow targets failed; shadows off", size, size);
        enabled = false;
        return false;
    }
    // [shadows] Antialias: the coverage drawn multisampled (with a depth buffer to match), else straight into m_cast.
    m_samples = PickSamples(D3DFMT_D24X8);
    if (m_samples != D3DMULTISAMPLE_NONE)
    {
        before = DeviceRefs(m_dev);
        if (FAILED(m_dev->CreateRenderTarget(size, size, D3DFMT_A8R8G8B8, m_samples, 0, FALSE, &m_castMs, nullptr)))
        {
            m_castMs = nullptr;
            m_samples = D3DMULTISAMPLE_NONE;
        }
        m_internalRefs += DeviceRefs(m_dev) - before;
    }
    if (!m_loggedSamples)
    {
        m_loggedSamples = true;
        if (g_config.shadowAntialias >= 2 && m_samples != D3DMULTISAMPLE_NONE)
            Log::Write("shadows: [shadows] Antialias=%u: the coverage drawn with %d samples a texel",
                       g_config.shadowAntialias, static_cast<int>(m_samples));
        else if (g_config.shadowAntialias >= 2)
            Log::Write("shadows: [shadows] Antialias=%u: no multisampling on this card (or out of memory); shadow edges "
                       "move a texel at a time", g_config.shadowAntialias);
    }
    // The terrain's depth from the sun (DrawSunDepth). Without it the shadows still work, as before: casters hidden
    // from the sun by the terrain cast too.
    if (!m_sunDepthTried)
    {
        m_sunDepthTried = true;
        before = DeviceRefs(m_dev);
        bool depthOk = false;
        // Multisampled as the coverage is (the formats tried in PickSamples' order); none: the coverage without depth.
        for (D3DFORMAT fmt : {D3DFMT_D24X8, D3DFMT_D24S8, D3DFMT_D16})
            if (SUCCEEDED(m_dev->CreateDepthStencilSurface(size, size, fmt, m_samples, 0, TRUE, &m_sunDepth,
                                                           nullptr)))
            {
                depthOk = true;
                break;
            }
        if (depthOk && !m_sunDepthVs)
            depthOk = SUCCEEDED(m_dev->CreateVertexShader(Tokens(g_sunDepthVS, sizeof(g_sunDepthVS)).data(),
                                                          &m_sunDepthVs)) &&
                      SUCCEEDED(m_dev->CreatePixelShader(Tokens(g_sunDepthPS, sizeof(g_sunDepthPS)).data(),
                                                         &m_sunDepthPs));
        m_internalRefs += DeviceRefs(m_dev) - before;
        if (!depthOk)
            Log::Write("shadows: no %ux%u depth buffer for the sun camera; trees and units hidden from the sun by the "
                       "terrain still cast",
                       size, size);
    }
    // Start the "previous frame" texture empty (no shadow) so the first frame can use it.
    SavedTarget saved;
    saved.Save(m_dev);
    m_dev->SetRenderTarget(0, m_litSurf);
    m_dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0x00000000, 1.0f, 0);
    saved.Restore(m_dev);
    Log::Write("shadows: created %ux%u coverage and shadow targets (max radius %g, darkness %g, sun %g,%g,%g)", size,
               size, g_config.shadowMaxRadius, g_config.shadowDarkness, g_config.sunDirection[0], g_config.sunDirection[1],
               g_config.sunDirection[2]);
    return true;
}

D3DMULTISAMPLE_TYPE Shadows::PickSamples(D3DFORMAT depth)
{
    if (g_config.shadowAntialias < 2)
        return D3DMULTISAMPLE_NONE;
    IDirect3D9* d3d = nullptr;
    D3DDEVICE_CREATION_PARAMETERS cp = {};
    if (FAILED(m_dev->GetDirect3D(&d3d)) || !d3d)
        return D3DMULTISAMPLE_NONE;
    D3DMULTISAMPLE_TYPE found = D3DMULTISAMPLE_NONE;
    if (SUCCEEDED(m_dev->GetCreationParameters(&cp)))
    {
        const BOOL windowed = TRUE;  // the answer is the same either way for render targets on current cards
        for (UINT n = (std::min)(g_config.shadowAntialias, 16u); n >= 2 && found == D3DMULTISAMPLE_NONE; --n)
        {
            const D3DMULTISAMPLE_TYPE t = static_cast<D3DMULTISAMPLE_TYPE>(n);
            if (FAILED(d3d->CheckDeviceMultiSampleType(cp.AdapterOrdinal, cp.DeviceType, D3DFMT_A8R8G8B8, windowed, t,
                                                       nullptr)))
                continue;
            for (D3DFORMAT fmt : {depth, D3DFMT_D24S8, D3DFMT_D16})
                if (SUCCEEDED(d3d->CheckDeviceMultiSampleType(cp.AdapterOrdinal, cp.DeviceType, fmt, windowed, t,
                                                              nullptr)))
                {
                    found = t;
                    break;
                }
        }
    }
    d3d->Release();
    return found;
}

void Shadows::Resolve()
{
    if (m_castMs && m_castSurf)
        m_dev->StretchRect(m_castMs, nullptr, m_castSurf, nullptr, D3DTEXF_NONE);
}

void Shadows::ReleaseDefault()
{
    m_frameSetup = false;
    m_havePrev = false;
    m_sunDepthTried = false;
    m_sunDepthDrawn = false;
    if (!m_cast && !m_castSurf && !m_castMs && !m_lit && !m_litSurf && !m_blurState && !m_overlayState && !m_sunDepth)
        return;  // nothing held (also runs from the destructor after the device is gone)
    ULONG before = DeviceRefs(m_dev);
    IUnknown* objects[] = {m_castSurf, m_cast, m_castMs, m_litSurf, m_lit, m_blurState, m_overlayState, m_sunDepth};
    for (IUnknown* o : objects)
        if (o)
            o->Release();
    m_castMs = nullptr;
    m_samples = D3DMULTISAMPLE_NONE;
    m_sunDepth = nullptr;
    m_castSurf = nullptr;
    m_cast = nullptr;
    m_litSurf = nullptr;
    m_lit = nullptr;
    m_blurState = nullptr;
    m_overlayState = nullptr;
    ULONG after = DeviceRefs(m_dev);
    m_internalRefs -= (before > after && m_internalRefs >= before - after) ? before - after : 0;
}

void Shadows::ReleaseAll()
{
    ReleaseDefault();
    IUnknown* objects[] = {m_terrainVs, m_terrainPs,   m_blurPs, m_riverFloodVs, m_riverFloodPs,
                           m_riverVs,   m_riverPs,     m_waterVs, m_waterPs, m_riverFlow,
                           m_terrainSheetVs, m_terrainSheetPs, m_mixTex, m_stampAtlas, m_stampPlots, m_coverTex,
                           m_sunDepthVs, m_sunDepthPs};
    for (IUnknown* o : objects)
        if (o)
            o->Release();
    m_sunDepthVs = nullptr;
    m_sunDepthPs = nullptr;
    m_coverTex = nullptr;
    m_coverVersion = 0;
    m_coverSheets.clear();
    m_coverSheetsLoaded = false;
    m_coverSheetOf.clear();
    m_riverFlow = nullptr;
    m_terrainSheetVs = nullptr;
    m_terrainSheetPs = nullptr;
    m_terrainSheetTried = false;
    m_mixTex = nullptr;
    m_mixVersion = 0;
    m_mixSheets.clear();
    m_mixSheetsLoaded = false;
    m_mixSheetOf.clear();
    m_stampAtlas = m_stampPlots = nullptr;
    m_stampVersion = 0;
    m_stampSheets.clear();
    m_stampLoaded = false;
    m_stampSheetOf.clear();
    m_riverFlowTried = false;
    m_terrainVs = m_riverFloodVs = m_riverVs = m_waterVs = nullptr;
    m_terrainPs = m_blurPs = m_riverFloodPs = m_riverPs = m_waterPs = nullptr;
    m_internalRefs = 0;
    m_blobTextures.Clear();
    m_noShadowTextures.Clear();
    m_surfaceTextures.Clear();
    m_paintedTextures.clear();
}

bool Shadows::MixFor(IDirect3DBaseTexture9* sheet)
{
    memset(m_mix, 0, sizeof(m_mix));
    MixedCoastMap map;
    if (!sheet || !MixedCoastPlots(map))
        return false;
    if (!m_mixSheetsLoaded)
    {
        m_mixSheetsLoaded = true;
        const std::vector<MixedCoastSheet> sheets = MixedCoastSheets();
        m_mixSheets.resize(sheets.size());
        for (size_t k = 0; k < sheets.size(); ++k)
        {
            m_mixSheets[k].match.Load(sheets[k].path, "[terrain tiles] MixedCoastBlend's blend sheets");
            m_mixSheets[k].terrain = sheets[k].terrain;
            m_mixSheets[k].rank = sheets[k].rank;
            m_mixSheets[k].overlay = sheets[k].overlay;
        }
    }
    auto it = m_mixSheetOf.find(sheet);
    if (it == m_mixSheetOf.end())
    {
        int which = -1;
        for (size_t k = 0; k < m_mixSheets.size() && which < 0; ++k)
            if (m_mixSheets[k].match.Contains(sheet))
                which = static_cast<int>(k);
        it = m_mixSheetOf.emplace(sheet, which).first;
    }
    if (it->second < 0)
        return false;
    // The plots' texture: made for the map's size, filled again when the data changes.
    if (m_mixTex && (m_mixSize[0] != map.width || m_mixSize[1] != map.height))
    {
        const ULONG before = DeviceRefs(m_dev);
        m_mixTex->Release();
        m_mixTex = nullptr;
        const ULONG after = DeviceRefs(m_dev);
        m_internalRefs -= (before > after && m_internalRefs >= before - after) ? before - after : 0;
    }
    if (!m_mixTex)
    {
        const ULONG before = DeviceRefs(m_dev);
        if (FAILED(m_dev->CreateTexture(map.width, map.height, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &m_mixTex,
                                        nullptr)))
        {
            m_mixTex = nullptr;
            return false;
        }
        m_internalRefs += DeviceRefs(m_dev) - before;
        m_mixSize[0] = map.width;
        m_mixSize[1] = map.height;
        m_mixVersion = map.version - 1;
    }
    if (m_mixVersion != map.version)
    {
        D3DLOCKED_RECT lr;
        if (FAILED(m_mixTex->LockRect(0, &lr, nullptr, 0)))
            return false;
        for (int y = 0; y < map.height; ++y)
        {
            uint8_t* row = static_cast<uint8_t*>(lr.pBits) + y * lr.Pitch;
            const uint8_t* from = map.rgba + static_cast<size_t>(y) * map.width * 4;
            for (int x = 0; x < map.width; ++x)  // A8R8G8B8: b, g, r, a in memory
            {
                row[x * 4 + 0] = from[x * 4 + 2];
                row[x * 4 + 1] = from[x * 4 + 1];
                row[x * 4 + 2] = from[x * 4 + 0];
                row[x * 4 + 3] = from[x * 4 + 3];
            }
        }
        m_mixTex->UnlockRect(0);
        m_mixVersion = map.version;
    }
    const MixSheet& s = m_mixSheets[it->second];
    const float mix[12] = {static_cast<float>(s.terrain), static_cast<float>(s.rank), s.overlay ? 1.0f : 0.0f, 1,
                           map.toPlot[0], map.toPlot[1], map.toPlot[2], 0,
                           static_cast<float>(map.width), static_cast<float>(map.height), map.wrapX ? 1.0f : 0.0f,
                           map.wrapY ? 1.0f : 0.0f};
    memcpy(m_mix, mix, sizeof(m_mix));
    return true;
}

bool Shadows::CoverFor(IDirect3DBaseTexture9* sheet)
{
    memset(m_cover, 0, sizeof(m_cover));
    JigsawCoverMap map;
    if (!sheet || !JigsawCover(map))
        return false;
    if (!m_coverSheetsLoaded)
    {
        m_coverSheetsLoaded = true;
        const std::vector<JigsawCoverSheet> sheets = JigsawCoverSheets();
        m_coverSheets.resize(sheets.size());
        for (size_t k = 0; k < sheets.size(); ++k)
        {
            m_coverSheets[k].match.Load(sheets[k].path, "[terrain tiles] JigsawPiecesNPaint's blend sheets");
            m_coverSheets[k].channel = sheets[k].channel;
        }
    }
    auto it = m_coverSheetOf.find(sheet);
    if (it == m_coverSheetOf.end())
    {
        int which = -1;
        for (size_t k = 0; k < m_coverSheets.size() && which < 0; ++k)
            if (m_coverSheets[k].match.Contains(sheet))
                which = static_cast<int>(k);
        it = m_coverSheetOf.emplace(sheet, which).first;
    }
    if (it->second < 0)
        return false;
    // The coverage texture: made for the map's size, filled again when the data changes.
    const int w = map.width * map.k, h = map.height * map.k;
    if (m_coverTex && (m_coverSize[0] != w || m_coverSize[1] != h))
    {
        const ULONG before = DeviceRefs(m_dev);
        m_coverTex->Release();
        m_coverTex = nullptr;
        const ULONG after = DeviceRefs(m_dev);
        m_internalRefs -= (before > after && m_internalRefs >= before - after) ? before - after : 0;
    }
    if (!m_coverTex)
    {
        const ULONG before = DeviceRefs(m_dev);
        if (FAILED(m_dev->CreateTexture(w, h, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &m_coverTex, nullptr)))
        {
            m_coverTex = nullptr;
            return false;
        }
        m_internalRefs += DeviceRefs(m_dev) - before;
        m_coverSize[0] = w;
        m_coverSize[1] = h;
        m_coverVersion = map.version - 1;
    }
    if (m_coverVersion != map.version)
    {
        D3DLOCKED_RECT lr;
        if (FAILED(m_coverTex->LockRect(0, &lr, nullptr, 0)))
            return false;
        for (int y = 0; y < h; ++y)
        {
            uint8_t* row = static_cast<uint8_t*>(lr.pBits) + y * lr.Pitch;
            const uint8_t* from = map.rgba + static_cast<size_t>(y) * w * 4;
            for (int x = 0; x < w; ++x)  // A8R8G8B8: b, g, r, a in memory
            {
                row[x * 4 + 0] = from[x * 4 + 2];
                row[x * 4 + 1] = from[x * 4 + 1];
                row[x * 4 + 2] = from[x * 4 + 0];
                row[x * 4 + 3] = from[x * 4 + 3];
            }
        }
        m_coverTex->UnlockRect(0);
        m_coverVersion = map.version;
    }
    m_coverWrap[0] = map.wrapX;
    m_coverWrap[1] = map.wrapY;
    // texel u is at plot u / k: uv = (plot x k + 0.5) / size, plot = world x toPlot.x + toPlot.yz
    const int c = m_coverSheets[it->second].channel;
    m_cover[c & 3] = 1;
    m_cover[4] = map.toPlot[0] / map.width;
    m_cover[5] = map.toPlot[0] / map.height;
    m_cover[6] = (map.toPlot[1] * map.k + 0.5f) / w;
    m_cover[7] = (map.toPlot[2] * map.k + 0.5f) / h;
    return true;
}

bool Shadows::StampAtlas()
{
    if (m_stampLoaded)
        return m_stampAtlas != nullptr;
    m_stampLoaded = true;
    const std::vector<std::vector<uint8_t>>& paintings = PlotStampsPaintings();
    std::vector<PlotStamps::ColourFile> files(paintings.size());
    std::string why;
    for (size_t k = 0; k < paintings.size(); ++k)
        if (!PlotStamps::ParseColourDds(paintings[k], files[k], why))
            return false;
    if (files.empty())
        return false;
    const PlotStamps::AtlasLayout a = PlotStamps::LayoutAtlas(static_cast<int>(files.size()), files[0].size);
    const ULONG before = DeviceRefs(m_dev);
    if (FAILED(m_dev->CreateTexture(a.Width(), a.Height(), a.levels, 0, files[0].dxt5 ? D3DFMT_DXT5 : D3DFMT_A8R8G8B8,
                                    D3DPOOL_MANAGED, &m_stampAtlas, nullptr)))
    {
        m_stampAtlas = nullptr;
        Log::Write("terrain tiles: the plot stamps' %dx%d atlas can't be made; the layers keep their blends", a.Width(),
                   a.Height());
        return false;
    }
    m_internalRefs += DeviceRefs(m_dev) - before;
    for (int level = 0; level < a.levels; ++level)
    {
        D3DLOCKED_RECT lr;
        if (FAILED(m_stampAtlas->LockRect(level, &lr, nullptr, 0)))
            continue;
        memset(lr.pBits, 0, static_cast<size_t>(lr.Pitch) * (files[0].dxt5 ? (a.Height() >> level) / 4 : a.Height() >> level));
        for (size_t k = 0; k < files.size(); ++k)
            PlotStamps::CopyCell(files[k], a, static_cast<int>(k), level, static_cast<uint8_t*>(lr.pBits), lr.Pitch);
        m_stampAtlas->UnlockRect(level);
    }
    m_stampCells[0] = a.cols;
    m_stampCells[1] = a.rows;
    const std::vector<PlotStampsSheet> sheets = PlotStampsSheets();
    m_stampSheets.resize(sheets.size());
    for (size_t k = 0; k < sheets.size(); ++k)
    {
        m_stampSheets[k].match.Load(sheets[k].path, "[terrain tiles] PlotStamps<n>Textures' sheets");
        m_stampSheets[k].grid = sheets[k].grid;
        m_stampSheets[k].over = sheets[k].over;
        m_stampSheets[k].multiply = sheets[k].multiply;
        m_stampSheets[k].layer = sheets[k].layer;
        m_stampSheets[k].detail = sheets[k].detail;
    }
    Log::Write("terrain tiles: plot stamps' paintings: %u in a %dx%d atlas, %d levels", static_cast<unsigned>(files.size()),
               a.Width(), a.Height(), a.levels);
    return true;
}

bool Shadows::StampFor(IDirect3DBaseTexture9* sheet)
{
    memset(m_stamp, 0, sizeof(m_stamp));
    PlotStampsMap map;
    if (!sheet || !PlotStampsCells(map) || !StampAtlas())
        return false;
    auto it = m_stampSheetOf.find(sheet);
    if (it == m_stampSheetOf.end())
    {
        int which = map.allLayers ? -1 : 0;
        for (size_t k = 0; k < m_stampSheets.size() && !which; ++k)
            if (m_stampSheets[k].match.Contains(sheet))
                which = static_cast<int>(k) + 1;
        it = m_stampSheetOf.emplace(sheet, which).first;
    }
    if (!it->second)
        return false;
    if (m_stampPlots && (m_stampSize[0] != map.width || m_stampSize[1] != map.height))
    {
        const ULONG before = DeviceRefs(m_dev);
        m_stampPlots->Release();
        m_stampPlots = nullptr;
        const ULONG after = DeviceRefs(m_dev);
        m_internalRefs -= (before > after && m_internalRefs >= before - after) ? before - after : 0;
    }
    if (!m_stampPlots)
    {
        const ULONG before = DeviceRefs(m_dev);
        if (FAILED(m_dev->CreateTexture(map.width, map.height, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &m_stampPlots,
                                        nullptr)))
        {
            m_stampPlots = nullptr;
            return false;
        }
        m_internalRefs += DeviceRefs(m_dev) - before;
        m_stampSize[0] = map.width;
        m_stampSize[1] = map.height;
        m_stampVersion = map.version - 1;
    }
    if (m_stampVersion != map.version)
    {
        D3DLOCKED_RECT lr;
        if (FAILED(m_stampPlots->LockRect(0, &lr, nullptr, 0)))
            return false;
        for (int y = 0; y < map.height; ++y)
        {
            uint32_t* row = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(lr.pBits) + y * lr.Pitch);
            for (int x = 0; x < map.width; ++x)
            {
                const uint8_t* at = &map.cells[(static_cast<size_t>(y) * map.width + x) * 2];
                row[x] = 0xFF000000u | (static_cast<uint32_t>(at[0]) << 16) | (static_cast<uint32_t>(at[1]) << 8);
            }
        }
        m_stampPlots->UnlockRect(0);
        m_stampVersion = map.version;
    }
    const StampSheet* s = it->second > 0 ? &m_stampSheets[it->second - 1] : nullptr;
    const float stamp[16] = {static_cast<float>(m_stampCells[0]), static_cast<float>(m_stampCells[1]),
                             s && s->grid ? 1.0f : 0.0f, 1,
                             map.toPlot[0], map.toPlot[1], map.toPlot[2], s ? s->detail : map.detail,
                             static_cast<float>(map.width), static_cast<float>(map.height), map.wrapX ? 1.0f : 0.0f,
                             map.wrapY ? 1.0f : 0.0f,
                             s ? static_cast<float>(s->layer) : 1.0f, (s ? s->over : map.over) ? 1.0f : 0.0f,
                             (s ? s->multiply : map.multiply) ? 1.0f : 0.0f, 0};
    memcpy(m_stamp, stamp, sizeof(m_stamp));
    return true;
}

bool Shadows::TargetIsBackBuffer()
{
    return TargetIsMainView(m_dev);
}

void Shadows::NewFrame()
{
    m_frameSetup = false;
    m_frameFailed = false;
    m_haveAnchor = false;
    m_landLightCount = 0;
    m_fowTexture = nullptr;
    m_frameCasters = m_frameReceivers = 0;
}

bool Shadows::MainViewProj(const ShaderInfo* vs, bool fixedFunction, float* vp)
{
    if (vs && vs->viewProj >= 0)
        return Camera::UnitWorldToClip(m_dev, *vs, vp);
    int wvpReg = -1, worldReg = -1;
    if (vs && vs->tree)
        wvpReg = vs->Reg("WorldViewProj", 2), worldReg = vs->Reg("World", 2);
    else if (vs && vs->btsTerrain)
        wvpReg = vs->Reg("mtxWorldViewProj", 2), worldReg = vs->world;
    if (wvpReg >= 0 && worldReg >= 0)
    {
        float wvp[16], rows[12], world[16], inv[16];
        if (FAILED(m_dev->GetVertexShaderConstantF(wvpReg, wvp, 4)) ||
            FAILED(m_dev->GetVertexShaderConstantF(worldReg, rows, 3)))
            return false;
        WorldFromRows(rows, world);
        if (!mat::Invert(world, inv))
            return false;
        mat::Mul(wvp, inv, vp);  // world -> clip
        return true;
    }
    if (!vs && fixedFunction)
    {
        // Row vectors: clip = p * VIEW * PROJECTION; register form is the transpose.
        D3DMATRIX view, proj;
        if (FAILED(m_dev->GetTransform(D3DTS_VIEW, &view)) || FAILED(m_dev->GetTransform(D3DTS_PROJECTION, &proj)))
            return false;
        float vpRow[16];  // VIEW * PROJECTION (row-vector form)
        for (int i = 0; i < 4; ++i)
            for (int j = 0; j < 4; ++j)
                vpRow[i * 4 + j] = view.m[i][0] * proj.m[0][j] + view.m[i][1] * proj.m[1][j] +
                                   view.m[i][2] * proj.m[2][j] + view.m[i][3] * proj.m[3][j];
        for (int i = 0; i < 4; ++i)
            for (int j = 0; j < 4; ++j)
                vp[i * 4 + j] = vpRow[j * 4 + i];
        return true;
    }
    return false;
}

namespace
{
// The ground point (z = h) the main camera shows at clip (cx, cy): solve clip x = cx w, clip y = cy w. False if the
// ray misses the ground (above the horizon) or the camera is degenerate.
bool GroundPoint(const float* vp, float h, float cx, float cy, float* out)
{
    float a0 = vp[0] - cx * vp[12], a1 = vp[1] - cx * vp[13], a2 = (vp[2] - cx * vp[14]) * h + vp[3] - cx * vp[15];
    float b0 = vp[4] - cy * vp[12], b1 = vp[5] - cy * vp[13], b2 = (vp[6] - cy * vp[14]) * h + vp[7] - cy * vp[15];
    float det = a0 * b1 - a1 * b0;
    if (std::fabs(det) < 1e-12f)
        return false;
    out[0] = (a1 * b2 - a2 * b1) / det;
    out[1] = (b0 * a2 - a0 * b2) / det;
    out[2] = h;
    return vp[12] * out[0] + vp[13] * out[1] + vp[14] * h + vp[15] > 0;  // in front of the camera
}
}

void Shadows::SetupFrame(const float* vp)
{
    if (m_frameFailed || !EnsureResources())
        return;
    const float h = waterHeight, maxR = g_config.shadowMaxRadius;
    // The view's footprint on the ground (z = water height): the screen centre and corners. A corner above the
    // horizon, or very far away, is pulled in along the screen edge towards the centre line.
    float c[3];
    if (!GroundPoint(vp, h, 0, 0, c))
    {
        m_frameFailed = true;  // e.g. looking at the sky: no shadows this frame
        return;
    }
    float pts[5][3] = {{c[0], c[1], c[2]}};
    int n = 1;
    for (float cx : {-1.0f, 1.0f})
        for (float cy : {-1.0f, 1.0f})
            for (float k = 1.0f; k > 0.05f; k -= 0.15f)
            {
                float p[3];
                if (GroundPoint(vp, h, cx, cy * k, p) && std::hypot(p[0] - c[0], p[1] - c[1]) < 3 * maxR)
                {
                    memcpy(pts[n++], p, sizeof(p));
                    break;
                }
            }

    // The sun camera: everything projected along the sun's travel direction onto the ground (z = water height), and
    // the shadow texture laid on the ground along the map's x and y. So its texels stay where they are on the ground
    // as the sun moves (the light cycle turns and tilts it a little every frame): only the shadows move, smoothly,
    // rather than every shadow edge being drawn afresh onto a turned grid each frame, shimmering. Depth is along the
    // sun. The sun is kept at least 6 degrees up for the projection (a lower sun's shadows would run off the map).
    float f[3] = {sunDirection[0], sunDirection[1], sunDirection[2]};
    Normalize(f);
    const float fz = (std::min)(f[2], -0.1f);
    const float along[2] = {-f[0] / fz, -f[1] / fz};  // ground shift per unit of height: the way shadows fall

    // Fit the footprint, plus a margin for casters standing at the edges. Half-widths are rounded up to 64 units and
    // the centre is snapped to whole texels, so panning doesn't make the shadows shimmer either.
    float lo[2] = {1e30f, 1e30f}, hi[2] = {-1e30f, -1e30f};
    for (int i = 0; i < n; ++i)
        for (int k = 0; k < 2; ++k)
            lo[k] = (std::min)(lo[k], pts[i][k]), hi[k] = (std::max)(hi[k], pts[i][k]);
    float half[2], mid[2];
    for (int k = 0; k < 2; ++k)
    {
        half[k] = std::ceil(((hi[k] - lo[k]) * 0.5f * 1.05f + 60.0f) / 64.0f) * 64.0f;
        mid[k] = (lo[k] + hi[k]) * 0.5f;
        if (half[k] > maxR)
        {
            // Too big (zoomed far out): keep the part nearest the screen centre.
            half[k] = maxR;
            mid[k] = (std::max)(lo[k] + maxR, (std::min)(hi[k] - maxR, c[k]));
        }
        const float texel = 2.0f * half[k] / static_cast<float>(g_config.shadowSize);
        mid[k] = std::floor(mid[k] / texel) * texel;
    }
    // x' = (x + along.x (z - h) - mid.x) / half.x, y' likewise; depth = f . p, centred on the view's centre.
    const float cf = Dot(f, c);
    float* m = m_lightVP;
    for (int k = 0; k < 2; ++k)
    {
        float* row = m + 4 * k;
        row[0] = k == 0 ? 1.0f / half[0] : 0.0f;
        row[1] = k == 1 ? 1.0f / half[1] : 0.0f;
        row[2] = along[k] / half[k];
        row[3] = (-along[k] * h - mid[k]) / half[k];
    }
    for (int i = 0; i < 3; ++i)
    {
        m[8 + i] = f[i] / (2.0f * kDepthRange);
        m[12 + i] = 0;
    }
    m[11] = 0.5f - cf / (2.0f * kDepthRange);
    m[15] = 1;
    mat::TextureProjection(m_lightVP, m_curShadowTex);
    // The footprint as a square on the ground, for the hill shadow mask (TerrainNormals::UpdateHills).
    float glo[2] = {1e30f, 1e30f}, ghi[2] = {-1e30f, -1e30f};
    for (int i = 0; i < n; ++i)
        for (int k = 0; k < 2; ++k)
            glo[k] = (std::min)(glo[k], pts[i][k]), ghi[k] = (std::max)(ghi[k], pts[i][k]);
    viewGround[0] = (glo[0] + ghi[0]) * 0.5f;
    viewGround[1] = (glo[1] + ghi[1]) * 0.5f;
    viewGround[2] = (std::max)(ghi[0] - glo[0], ghi[1] - glo[1]) * 0.5f;

    SavedTarget saved;
    saved.Save(m_dev);
    m_dev->SetRenderTarget(0, CastTarget());
    m_dev->SetDepthStencilSurface(m_sunDepth);
    m_dev->Clear(0, nullptr, m_sunDepth ? D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER : D3DCLEAR_TARGET, 0x00000000, 1.0f, 0);
    saved.Restore(m_dev);
    m_sunDepthDrawn = false;
    m_frameSetup = true;
    if (!m_loggedSetup)
    {
        m_loggedSetup = true;
        Log::Write("shadows: first sun camera centred at %g,%g,%g, area %gx%g", c[0], c[1], c[2], 2 * half[0],
                   2 * half[1]);
    }
}

bool Shadows::BlobShadow()
{
    if (!enabled)
        return false;
    IDirect3DBaseTexture9* base = nullptr;
    if (FAILED(m_dev->GetTexture(0, &base)) || !base)
        return false;
    const bool blob = m_blobTextures.Contains(base);
    base->Release();
    if (blob)
    {
        // BtS draws each unit's blob just before the unit's own meshes: its position anchors the unit's rigid parts.
        D3DMATRIX world;
        if (SUCCEEDED(m_dev->GetTransform(D3DTS_WORLD, &world)))
        {
            m_anchor[0] = world._41;
            m_anchor[1] = world._42;
            m_anchor[2] = world._43;
            m_haveAnchor = true;
        }
    }
    return blob;
}

namespace
{
// Black texture: every colour in the top level at most 64 of 255 (BtS's painted shadows: <= 8, the courthouse's 49;
// roads, resources and the oil seep: 246-255). DXT: the two colour endpoints of every block; A8R8G8B8: every texel.
bool BlackTexture(IDirect3DTexture9* tex)
{
    D3DSURFACE_DESC d = {};
    if (FAILED(tex->GetLevelDesc(0, &d)) || d.Pool == D3DPOOL_DEFAULT)
        return false;
    const bool dxt1 = d.Format == D3DFMT_DXT1, dxt35 = d.Format == D3DFMT_DXT3 || d.Format == D3DFMT_DXT5,
               argb = d.Format == D3DFMT_A8R8G8B8;
    if (!dxt1 && !dxt35 && !argb)
        return false;
    D3DLOCKED_RECT lr;
    if (FAILED(tex->LockRect(0, &lr, nullptr, D3DLOCK_READONLY)))
        return false;
    const int kMax = 64;
    bool black = true;
    if (argb)
    {
        for (UINT y = 0; y < d.Height && black; ++y)
        {
            const DWORD* row = reinterpret_cast<const DWORD*>(static_cast<const BYTE*>(lr.pBits) + y * lr.Pitch);
            for (UINT x = 0; x < d.Width && black; ++x)
                black = ((row[x] >> 16) & 0xFF) <= kMax && ((row[x] >> 8) & 0xFF) <= kMax && (row[x] & 0xFF) <= kMax;
        }
    }
    else
    {
        const UINT blockBytes = dxt1 ? 8 : 16, colourAt = dxt1 ? 0 : 8;
        const UINT bw = (std::max)(1u, d.Width / 4), bh = (std::max)(1u, d.Height / 4);
        for (UINT by = 0; by < bh && black; ++by)
        {
            const BYTE* row = static_cast<const BYTE*>(lr.pBits) + by * lr.Pitch;
            for (UINT bx = 0; bx < bw && black; ++bx)
                for (int k = 0; k < 2 && black; ++k)
                {
                    WORD c = *reinterpret_cast<const WORD*>(row + bx * blockBytes + colourAt + k * 2);  // RGB 565
                    int r = ((c >> 11) & 31) * 255 / 31, g = ((c >> 5) & 63) * 255 / 63, b = (c & 31) * 255 / 31;
                    black = r <= kMax && g <= kMax && b <= kMax;
                }
        }
    }
    tex->UnlockRect(0);
    return black;
}
}

bool Shadows::SamplesFogOfWar(DWORD stages)
{
    // World decals sample this frame's fog-of-war texture (the terrain draw's s1); interface overlays drawn on the
    // ground (area borders, World Builder highlights, Dark_Background_Overlay.dds) don't.
    for (DWORD s = 0; s < stages && m_fowTexture; ++s)
    {
        IDirect3DBaseTexture9* t = nullptr;
        m_dev->GetTexture(s, &t);
        bool fow = t == m_fowTexture;
        if (t)
            t->Release();
        if (fow)
            return true;
    }
    return false;
}

bool Shadows::PaintedShadow()
{
    DWORD blend = FALSE;
    m_dev->GetRenderState(D3DRS_ALPHABLENDENABLE, &blend);
    IDirect3DBaseTexture9* base = nullptr;
    if (!blend || !SamplesFogOfWar(8) || FAILED(m_dev->GetTexture(0, &base)) || !base)
        return false;
    bool painted = false;
    if (base->GetType() == D3DRTYPE_TEXTURE)
    {
        // Only "black" is cached (and dropped when a new texture takes the address: ForgetTexture). A "no" is checked
        // again each time: cheap, as the scan stops at the first coloured block, and safe if the game reuses an
        // address or fills a texture after first drawing it.
        painted = m_paintedTextures.count(base) != 0;
        if (!painted && BlackTexture(static_cast<IDirect3DTexture9*>(base)))
        {
            m_paintedTextures.emplace(base, true);
            painted = true;
        }
    }
    base->Release();
    return painted;
}

bool Shadows::BuildingPart(DWORD fvf)
{
    // Buildings, improvements, wonders: solid (depth-writing) lit fixed-function meshes. Ground decals and interface
    // overlays don't write depth; units' skinned and rigid parts are found separately.
    if (!g_config.buildingShadows || (fvf & D3DFVF_POSITION_MASK) != D3DFVF_XYZ || !(fvf & D3DFVF_NORMAL))
        return false;
    DWORD zwrite = FALSE, lighting = FALSE;
    m_dev->GetRenderState(D3DRS_ZWRITEENABLE, &zwrite);
    m_dev->GetRenderState(D3DRS_LIGHTING, &lighting);
    // Not things floating on the water (resource wave rings: clams, fish), only what stands above it.
    D3DMATRIX world;
    if (!zwrite || !lighting || FAILED(m_dev->GetTransform(D3DTS_WORLD, &world)) ||
        world._43 < waterHeight + 5.0f)
        return false;
    return !PaintedShadow();
}

bool Shadows::NoShadowTexture()
{
    // Any stage: a unit flag's cloth has the player's colours on stages 0-2 and its own *_Flag_Base.dds on stage 3.
    for (DWORD stage = 0; stage < 8; ++stage)
    {
        IDirect3DBaseTexture9* base = nullptr;
        if (FAILED(m_dev->GetTexture(stage, &base)) || !base)
            continue;
        const bool listed = m_noShadowTextures.Contains(base) || m_surfaceTextures.Contains(base);
        base->Release();
        if (listed)
            return true;
    }
    return false;
}

bool Shadows::WaterSurface()
{
    IDirect3DBaseTexture9* base = nullptr;
    if (FAILED(m_dev->GetTexture(0, &base)) || !base)
        return false;
    const bool listed = m_surfaceTextures.Contains(base);
    base->Release();
    return listed;
}

bool Shadows::TreeGround(const ShaderInfo& vs, const float* world, float& ground)
{
    // fHeightOffset0 (one per tree of the patch, local z): the height of a standing tree's spot; a hidden tree's is
    // -200, and one growing or shrinking is between the two. The patch's ground is the lowest standing tree's (on
    // a slope, uphill trees still slide a little); remembered per patch for when none is standing.
    const int reg = vs.Reg("fHeightOffset0", 2);
    if (reg < 0)
        return false;
    float offsets[64 * 4];
    m_dev->GetVertexShaderConstantF(static_cast<UINT>(reg), offsets, 64);
    float lowest = 1e30f;
    for (int i = 0; i < 64; ++i)
        if (offsets[i * 4] > -40.0f)
            lowest = (std::min)(lowest, offsets[i * 4]);
    const int64_t key = (static_cast<int64_t>(std::lround(world[3])) << 32) ^ (std::lround(world[7]) & 0xFFFFFFFF);
    if (lowest < 1e30f)
        m_treeGround[key] = lowest;
    else
    {
        auto it = m_treeGround.find(key);
        if (it == m_treeGround.end())
            return false;
        lowest = it->second;
    }
    ground = world[10] * lowest + world[11];  // world z of the local point (0, 0, lowest)
    return true;
}

bool Shadows::SolidMesh(DWORD fvf)
{
    if ((fvf & D3DFVF_POSITION_MASK) != D3DFVF_XYZ || !(fvf & D3DFVF_NORMAL))
        return false;
    DWORD zwrite = FALSE;
    m_dev->GetRenderState(D3DRS_ZWRITEENABLE, &zwrite);
    return zwrite != FALSE;
}

bool Shadows::RigidUnitPart(DWORD fvf)
{
    // Weapons, shields, catapult parts...: fixed-function, not skinned, lit (normals), writing depth, and placed
    // where the last blob shadow was (within a third of a plot, from the ground to well above head height).
    D3DMATRIX world;
    if (!m_haveAnchor || !SolidMesh(fvf) || FAILED(m_dev->GetTransform(D3DTS_WORLD, &world)))
        return false;
    float dz = world._43 - m_anchor[2];
    return std::hypot(world._41 - m_anchor[0], world._42 - m_anchor[1]) < 60.0f && dz > -30.0f && dz < 150.0f;
}

bool Shadows::UnitPart(DWORD fvf, const float* light)
{
    if (!light)
        return RigidUnitPart(fvf);
    bool land = false;
    for (int i = 0; i < m_landLightCount && !land; ++i)
        land = memcmp(m_landLights[i], light, sizeof(m_landLights[i])) == 0;
    if (!m_haveAnchor)
    {
        if (!land && m_landLightCount < 4 && SolidMesh(fvf))
            memcpy(m_landLights[m_landLightCount++], light, sizeof(m_landLights[0]));
        return false;
    }
    if (!RigidUnitPart(fvf))
        return false;
    if (land)
        return !m_unitsLitApart;
    m_unitsLitApart = m_unitsLitApart || m_landLightCount > 0;
    return true;
}

bool Shadows::MaybeReceiver(const ShaderInfo& vs)
{
    return vs.btsTerrain || vs.codeHash == kRiverFloodVs || vs.codeHash == kRiverVs;
}

bool Shadows::DrawReceiver(const ShaderInfo& vs, const ShaderInfo* ps, const std::function<HRESULT()>& draw,
                           HRESULT& hr)
{
    if (!ps)
        return false;
    const bool river = vs.codeHash == kRiverVs && ps->codeHash == kRiverPs;
    const bool riverExtras = river && (riverSun || (riverGlint > 0 && glintSky) || riverShimmer > 0);
    const bool flood = vs.codeHash == kRiverFloodVs && ps->codeHash == kRiverFloodPs;
    const bool floodExtras = flood && floodLight;
    if (!enabled && !terrainLight && !riverExtras && !floodExtras)
        return false;
    // BtS's terrain shader with exactly the registers and samplers our copy assumes, or one of the two river passes.
    IDirect3DVertexShader9** ourVs = nullptr;
    IDirect3DPixelShader9** ourPs = nullptr;
    bool terrain = false;
    if (vs.btsTerrain && vs.Reg("mtxWorldViewProj", 2) == 0 && vs.world == 4 && vs.Reg("mtxFOW", 2) == 7 &&
        vs.Reg("mtxLightmap", 2) == 9 && vs.Reg("fDetailTexScaling", 2) == 11 &&
        (ps->Reg("TerrainBase", 3) == 0 || ps->Reg("TerrainBase0", 3) == 0) &&  // the older builds' name
        ps->Reg("TerrainFOWar", 3) == 1 && ps->Reg("TerrainLightmap", 3) == 2 && ps->Reg("TerrainDetail", 3) == 3)
        ourVs = &m_terrainVs, ourPs = &m_terrainPs, terrain = true;
    else if (!enabled && !riverExtras && !floodExtras)
        return false;  // lighting alone: the river's colours are constants, so only its sun and glint need our shader,
                       // and the floodplain its light
    else if (flood)
        ourVs = &m_riverFloodVs, ourPs = &m_riverFloodPs;
    else if (river)
        ourVs = &m_riverVs, ourPs = &m_riverPs;
    else
        return false;
    if (!TargetIsBackBuffer())
        return false;
    if (enabled && terrain && !m_frameSetup)
    {
        float vp[16];
        if (MainViewProj(&vs, false, vp))
            SetupFrame(vp);
    }
    if ((enabled && !m_havePrev && !terrainLight) || !EnsureShaders())
        return false;
    if (terrain)
    {
        // The fog-of-war texture (TerrainFOWar, s1): world decals sample it too, interface overlays don't (DrawDecal).
        IDirect3DBaseTexture9* fow = nullptr;
        m_dev->GetTexture(1, &fow);
        m_fowTexture = fow;  // compared only, never used
        if (fow)
            fow->Release();
    }
    // The Shader Model 3 terrain shader: the blend sheet (s0) read inside its tile ([textures] BlendTileClamp).
    m_sheetPass = false;
    m_sheet[0] = m_sheet[1] = m_sheet[2] = m_sheet[3] = 0;
    if (terrain)
    {
        IDirect3DBaseTexture9* sheet = nullptr;
        m_dev->GetTexture(0, &sheet);
        // A blend sheet: 4 tiles across, whole tiles down, at least 4 texels a tile.
        D3DSURFACE_DESC d = {};
        if (g_config.blendTileClamp && sheet && sheet->GetType() == D3DRTYPE_TEXTURE &&
            SUCCEEDED(static_cast<IDirect3DTexture9*>(sheet)->GetLevelDesc(0, &d)) && d.Width >= 16 &&
            (d.Height * 4) % d.Width == 0)
        {
            m_sheet[0] = static_cast<float>(d.Width);
            m_sheet[1] = static_cast<float>(d.Height);
            m_sheet[3] = 1;
        }
        MixFor(sheet);
        StampFor(sheet);
        const bool covered = CoverFor(sheet);
        if (sheet)
            sheet->Release();
        // ...also for TerrainShading mesh: each triangle's slope needs the screen derivatives Shader Model 3 has
        const bool sheetShader = m_sheet[3] > 0 || m_mix[3] > 0 || m_stamp[3] > 0 || covered ||
                                 (terrainLight && (shading[1] > 0 || fineNormals));
        if (sheetShader && !m_terrainSheetTried)
        {
            m_terrainSheetTried = true;
            const ULONG before = DeviceRefs(m_dev);
            if (FAILED(m_dev->CreateVertexShader(Tokens(g_terrainSm3VS, sizeof(g_terrainSm3VS)).data(),
                                                 &m_terrainSheetVs)) ||
                FAILED(m_dev->CreatePixelShader(Tokens(g_terrainSm3PS, sizeof(g_terrainSm3PS)).data(),
                                                &m_terrainSheetPs)))
                Log::Write("terrain: the Shader Model 3 terrain shader can't be made on this card; blend sheets read as "
                           "BtS reads them");
            m_internalRefs += DeviceRefs(m_dev) - before;
        }
        if (sheetShader && m_terrainSheetVs && m_terrainSheetPs)
        {
            m_sheetPass = true;
            ourVs = &m_terrainSheetVs;
            ourPs = &m_terrainSheetPs;
            if (m_sheet[3] > 0 && !m_loggedClamp)
            {
                m_loggedClamp = true;
                Log::Write("terrain: blend sheets read inside each square's tile at every mip (first %.0fx%.0f, tiles "
                           "%.0f texels)", m_sheet[0], m_sheet[1], m_sheet[0] / 4);
            }
        }
    }
    if (river)
    {
        // River_Shader P1: what our copy adds (SetRiverConstants), BtS's values back after.
        const D3DSAMPLERSTATETYPE states[7] = {D3DSAMP_ADDRESSU,  D3DSAMP_ADDRESSV,  D3DSAMP_ADDRESSW,   D3DSAMP_MAGFILTER,
                                               D3DSAMP_MINFILTER, D3DSAMP_MIPFILTER, D3DSAMP_SRGBTEXTURE};
        float oldLight[4], oldEye[4], oldPsc[28];
        DWORD oldSamp[2][7], oldMip = D3DTEXF_NONE;
        IDirect3DBaseTexture9* oldTex[2] = {};
        const DWORD stages[2] = {3, 5};  // the flow map, the sky texture
        m_dev->GetVertexShaderConstantF(12, oldLight, 1);
        m_dev->GetVertexShaderConstantF(24, oldEye, 1);
        m_dev->GetPixelShaderConstantF(12, oldPsc, 7);
        m_dev->GetSamplerState(0, D3DSAMP_MIPFILTER, &oldMip);
        for (int s = 0; s < 2; ++s)
        {
            m_dev->GetTexture(stages[s], &oldTex[s]);
            for (int k = 0; k < 7; ++k)
                m_dev->GetSamplerState(stages[s], states[k], &oldSamp[s][k]);
        }
        SetRiverConstants();
        hr = DrawShadowed(*ourVs, *ourPs, draw, false);
        m_dev->SetVertexShaderConstantF(12, oldLight, 1);
        m_dev->SetVertexShaderConstantF(24, oldEye, 1);
        m_dev->SetPixelShaderConstantF(12, oldPsc, 7);
        m_dev->SetSamplerState(0, D3DSAMP_MIPFILTER, oldMip);
        for (int s = 0; s < 2; ++s)
        {
            m_dev->SetTexture(stages[s], oldTex[s]);
            for (int k = 0; k < 7; ++k)
                m_dev->SetSamplerState(stages[s], states[k], oldSamp[s][k]);
            if (oldTex[s])
                oldTex[s]->Release();
        }
    }
    else if (flood)
    {
        // River_Shader P0: the change of light (PS c12; 1 = as BtS), BtS's value back after.
        float oldLight[4];
        m_dev->GetPixelShaderConstantF(12, oldLight, 1);
        const float light[4] = {floodLight ? floodLight[0] : 1.0f, floodLight ? floodLight[1] : 1.0f,
                                floodLight ? floodLight[2] : 1.0f, 1.0f};
        m_dev->SetPixelShaderConstantF(12, light, 1);
        hr = DrawShadowed(*ourVs, *ourPs, draw, false);
        m_dev->SetPixelShaderConstantF(12, oldLight, 1);
        if (floodLight && !m_loggedFloodLight)
        {
            m_loggedFloodLight = true;
            Log::Write("lighting: first floodplain lit by the terrain's change of light (BtS draws it unlit)");
        }
    }
    else
        hr = DrawShadowed(*ourVs, *ourPs, draw, terrain);
    if (terrain && enabled && m_frameSetup && SUCCEEDED(hr))
        DrawSunDepth(draw);
    ++m_frameReceivers;
    return true;
}

bool Shadows::CasterDepthBias()
{
    if (m_casterBiasCaps < 0)
    {
        D3DCAPS9 caps = {};
        m_casterBiasCaps = SUCCEEDED(m_dev->GetDeviceCaps(&caps)) && (caps.RasterCaps & D3DPRASTERCAPS_DEPTHBIAS) ? 1 : 0;
        Log::Write(m_casterBiasCaps ? "shadows: buildings and features: only what is above the ground casts (units and "
                                      "trees keep their feet and trunks)"
                                    : "shadows: no depth bias on this card: buildings' and features' parts up to %.0f "
                                      "below the ground still cast",
                   kSunDepthBias);
    }
    return m_casterBiasCaps == 1;
}

void Shadows::DrawSunDepth(const std::function<HRESULT()>& draw)
{
    if (!m_sunDepth || !m_sunDepthVs || !m_sunDepthPs)
        return;
    const D3DRENDERSTATETYPE states[] = {D3DRS_ZENABLE,          D3DRS_ZWRITEENABLE,     D3DRS_ZFUNC,
                                         D3DRS_CULLMODE,         D3DRS_ALPHABLENDENABLE, D3DRS_ALPHATESTENABLE,
                                         D3DRS_COLORWRITEENABLE, D3DRS_FOGENABLE,        D3DRS_CLIPPLANEENABLE,
                                         D3DRS_STENCILENABLE,    D3DRS_SCISSORTESTENABLE, D3DRS_DEPTHBIAS,
                                         D3DRS_SLOPESCALEDEPTHBIAS, D3DRS_MULTISAMPLEANTIALIAS,
                                         D3DRS_MULTISAMPLEMASK};
    DWORD old[sizeof(states) / sizeof(states[0])];
    for (size_t k = 0; k < sizeof(states) / sizeof(states[0]); ++k)
        m_dev->GetRenderState(states[k], &old[k]);
    IDirect3DVertexShader9* oldVs = nullptr;
    IDirect3DPixelShader9* oldPs = nullptr;
    m_dev->GetVertexShader(&oldVs);
    m_dev->GetPixelShader(&oldPs);
    float oldVsc[20], rows[12], world[16], wvp[20];
    m_dev->GetVertexShaderConstantF(0, oldVsc, 5);
    m_dev->GetVertexShaderConstantF(4, rows, 3);  // BtS's mtxWorld
    WorldFromRows(rows, world);
    mat::Mul(m_lightVP, world, wvp);
    // c4.x, in the sun camera's depth units
    wvp[16] = (CasterDepthBias() ? kStaticSunDepthBias : kSunDepthBias) / (2.0f * kDepthRange);
    wvp[17] = wvp[18] = wvp[19] = 0;

    SavedTarget saved;
    saved.Save(m_dev);
    m_dev->SetRenderTarget(0, CastTarget());
    m_dev->SetDepthStencilSurface(m_sunDepth);
    m_dev->SetVertexShader(m_sunDepthVs);
    m_dev->SetRenderState(D3DRS_MULTISAMPLEANTIALIAS, TRUE);
    m_dev->SetRenderState(D3DRS_MULTISAMPLEMASK, 0xFFFFFFFF);
    m_dev->SetPixelShader(m_sunDepthPs);
    m_dev->SetVertexShaderConstantF(0, wvp, 5);
    m_dev->SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE);
    m_dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
    m_dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
    m_dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    m_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    m_dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    m_dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0);
    m_dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    m_dev->SetRenderState(D3DRS_CLIPPLANEENABLE, 0);
    m_dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    m_dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    // Slopes steep to the sun change depth fast across a texel: push them back more, so a unit on one still casts.
    const float slope = 2.0f, none = 0.0f;
    DWORD slopeBits, noneBits;
    memcpy(&slopeBits, &slope, 4);
    memcpy(&noneBits, &none, 4);
    m_dev->SetRenderState(D3DRS_DEPTHBIAS, noneBits);
    m_dev->SetRenderState(D3DRS_SLOPESCALEDEPTHBIAS, slopeBits);
    if (SUCCEEDED(draw()))
        m_sunDepthDrawn = true;
    m_dev->SetVertexShaderConstantF(0, oldVsc, 5);
    m_dev->SetVertexShader(oldVs);
    m_dev->SetPixelShader(oldPs);
    if (oldVs)
        oldVs->Release();
    if (oldPs)
        oldPs->Release();
    for (size_t k = 0; k < sizeof(states) / sizeof(states[0]); ++k)
        m_dev->SetRenderState(states[k], old[k]);
    saved.Restore(m_dev);
    if (m_sunDepthDrawn && !m_loggedSunDepth)
    {
        m_loggedSunDepth = true;
        Log::Write("shadows: the terrain drawn into the sun camera's depth: trees and units it hides from the sun cast "
                   "no shadow");
    }
}

void Shadows::SetRiverConstants()
{
    // BtS's own: mtxWorldViewProj (c0-c3), mtxWorld (c4-c6), the river's sun colour (PS c0).
    float wvp[16], world[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}, worldInv[16];
    m_dev->GetVertexShaderConstantF(0, wvp, 4);
    m_dev->GetVertexShaderConstantF(4, world, 3);
    float eye[4] = {0, 0, 1, 0}, colour[4] = {}, rot[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    IDirect3DBaseTexture9* sky = nullptr;
    if (mat::Invert(world, worldInv))
    {
        // World -> the river's object space: a point (w = 1) or a direction (w = 0).
        auto toObject = [&](const float* v, float w, float* out) {
            for (int r = 0; r < 3; ++r)
                out[r] = worldInv[r * 4] * v[0] + worldInv[r * 4 + 1] * v[1] + worldInv[r * 4 + 2] * v[2] + worldInv[r * 4 + 3] * w;
        };
        auto normalize = [](float* v) {
            const float len = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
            for (int k = 0; k < 3; ++k)
                v[k] /= len > 0 ? len : 1;
            return len > 0;
        };
        if (riverSun)
        {
            // As River.fx: -f3SunLightDir times the inverse world matrix (the direction unit length first).
            float towards[3] = {-riverSun[0], -riverSun[1], -riverSun[2]}, light[4];
            m_dev->GetVertexShaderConstantF(12, light, 1);
            if (normalize(towards))
            {
                toObject(towards, 0, light);
                m_dev->SetVertexShaderConstantF(12, light, 1);
            }
        }
        // The camera: where clip x, y and w are all 0 (the view-projection's rows 0, 1 and 3), found as the 4D cross
        // product of those rows. w = 0: a view without perspective, the camera that way off (taken as up).
        float vp[16];
        mat::Mul(wvp, worldInv, vp);
        const float* r[3] = {vp, vp + 4, vp + 12};
        double e[4];
        for (int k = 0; k < 4; ++k)
        {
            int c[3], n = 0;
            for (int j = 0; j < 4; ++j)
                if (j != k)
                    c[n++] = j;
            const double det = r[0][c[0]] * (static_cast<double>(r[1][c[1]]) * r[2][c[2]] - static_cast<double>(r[1][c[2]]) * r[2][c[1]]) -
                               r[0][c[1]] * (static_cast<double>(r[1][c[0]]) * r[2][c[2]] - static_cast<double>(r[1][c[2]]) * r[2][c[0]]) +
                               r[0][c[2]] * (static_cast<double>(r[1][c[0]]) * r[2][c[1]] - static_cast<double>(r[1][c[1]]) * r[2][c[0]]);
            e[k] = k % 2 ? -det : det;
        }
        const double size = std::sqrt(e[0] * e[0] + e[1] * e[1] + e[2] * e[2]);
        if (size > 0)
        {
            const bool point = std::fabs(e[3]) > 1e-6 * size;
            const double scale = point ? 1 / e[3] : (e[2] < 0 ? -1 : 1) / size;
            for (int k = 0; k < 3; ++k)
                eye[k] = static_cast<float>(e[k] * scale);
            eye[3] = point ? 1.0f : 0.0f;
        }
        float fade = 0;
        if (riverGlint > 0 && glintSky && (sky = glintSky(vp, rot, fade)) != nullptr)
        {
            float sun[4] = {};
            m_dev->GetPixelShaderConstantF(0, sun, 1);  // f3SunLightDiffuse: the river's sun (the lighting's River sun)
            const float k = riverGlint / 128.0f * fade;
            for (int c = 0; c < 3; ++c)
                colour[c] = (std::max)(0.0f, sun[c]) * k;
        }
    }
    m_dev->SetVertexShaderConstantF(24, eye, 1);
    m_dev->SetPixelShaderConstantF(12, colour, 1);
    m_dev->SetPixelShaderConstantF(13, rot, 3);
    // The sky texture as the sea's water draw has it (its alpha read linear: sRGB off); the flow map without mips.
    const D3DSAMPLERSTATETYPE states[7] = {D3DSAMP_ADDRESSU,  D3DSAMP_ADDRESSV,  D3DSAMP_ADDRESSW,   D3DSAMP_MAGFILTER,
                                           D3DSAMP_MINFILTER, D3DSAMP_MIPFILTER, D3DSAMP_SRGBTEXTURE};
    const DWORD values[7] = {D3DTADDRESS_CLAMP, D3DTADDRESS_CLAMP, D3DTADDRESS_CLAMP, D3DTEXF_LINEAR,
                             D3DTEXF_LINEAR,    D3DTEXF_LINEAR,    FALSE};
    m_dev->SetTexture(5, sky);
    for (int k = 0; k < 7; ++k)
        m_dev->SetSamplerState(5, states[k], values[k]);

    // The ripples' sway: two copies of the normal map, each swayed along the channel by its own slow swing (3.5 and
    // about 4.9 seconds), so they shift against each other; riverShimmer texels each way, in texture units (the
    // normal map's size). Read with mipmaps, so fine ripples don't flicker and crawl when zoomed out.
    float shimmer[8] = {};
    IDirect3DTexture9* flow = riverShimmer > 0 || sky ? RiverFlow() : nullptr;  // its alpha keeps the glint to the water
    IDirect3DBaseTexture9* normals = nullptr;
    m_dev->GetTexture(0, &normals);
    D3DSURFACE_DESC desc = {};
    if (riverShimmer > 0 && flow && normals && normals->GetType() == D3DRTYPE_TEXTURE &&
        SUCCEEDED(static_cast<IDirect3DTexture9*>(normals)->GetLevelDesc(0, &desc)) && desc.Width && desc.Height)
    {
        const float t = g_config.waterTime >= 0 ? g_config.waterTime : (GetTickCount() - m_riverStart) / 1000.0f;
        const float kTwoPi = 6.2831853f, a = riverShimmer * std::sin(kTwoPi * t / 3.5f),
                    b = riverShimmer * std::sin(kTwoPi * t / 4.9f + 2.1f);
        const float s[8] = {a / desc.Width, a / desc.Height, b / desc.Width, b / desc.Height, 0.41f, 0, 0, 0};
        memcpy(shimmer, s, sizeof(s));
    }
    m_dev->SetPixelShaderConstantF(16, shimmer, 2);
    // No glint off a normal map without ripples (river_shadow.hlsl says why).
    if (sky && !(normals && normals->GetType() == D3DRTYPE_TEXTURE && RiverRipples(static_cast<IDirect3DTexture9*>(normals))))
    {
        const float none[4] = {};
        m_dev->SetPixelShaderConstantF(12, none, 1);
    }
    if (normals)
        normals->Release();
    m_dev->SetTexture(3, flow);
    const DWORD flowValues[7] = {D3DTADDRESS_WRAP, D3DTADDRESS_WRAP, D3DTADDRESS_WRAP, D3DTEXF_LINEAR,
                                 D3DTEXF_LINEAR,   D3DTEXF_NONE,     FALSE};
    for (int k = 0; k < 7; ++k)
        m_dev->SetSamplerState(3, states[k], flowValues[k]);
    m_dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
}

bool Shadows::RiverRipples(IDirect3DTexture9* normals)
{
    DWORD known = 0, size = sizeof(known);
    if (SUCCEEDED(normals->GetPrivateData(kRipplesData, &known, &size)) && size == sizeof(known))
        return known != 0;
    // Read at the flow map's texels that are in a channel, so banks and other paint in the map don't count.
    D3DSURFACE_DESC d = {};
    D3DLOCKED_RECT lr = {};
    normals->GetLevelDesc(0, &d);
    const bool dxt1 = d.Format == D3DFMT_DXT1;
    const bool dxt = dxt1 || d.Format == D3DFMT_DXT2 || d.Format == D3DFMT_DXT3 || d.Format == D3DFMT_DXT4 ||
                     d.Format == D3DFMT_DXT5;
    const bool rgb32 = d.Format == D3DFMT_A8R8G8B8 || d.Format == D3DFMT_X8R8G8B8;
    double sum[2] = {}, squares[2] = {}, spread = 0;
    unsigned count = 0;
    if ((dxt || rgb32) && SUCCEEDED(normals->LockRect(0, &lr, nullptr, D3DLOCK_READONLY | D3DLOCK_NO_DIRTY_UPDATE)))
    {
        for (unsigned y = 0; y < kRiverFlowHeight; ++y)
            for (unsigned x = 0; x < kRiverFlowWidth; ++x)
            {
                if (g_riverFlow[(y * kRiverFlowWidth + x) * 4 + 2] < 128)
                    continue;
                const UINT tx = (2 * x + 1) * d.Width / (2 * kRiverFlowWidth);
                const UINT ty = (2 * y + 1) * d.Height / (2 * kRiverFlowHeight);
                const uint8_t* row = static_cast<const uint8_t*>(lr.pBits) + static_cast<size_t>(lr.Pitch) * (dxt ? ty / 4 : ty);
                double c[2];  // red, green
                if (dxt)
                {
                    // the block's two end colours (5:6:5), and how far this texel is from the first to the second
                    uint16_t ends[2];
                    const uint8_t* block = row + (tx / 4) * (dxt1 ? 8 : 16) + (dxt1 ? 0 : 8);
                    memcpy(ends, block, sizeof(ends));
                    const int index = block[4 + ty % 4] >> (tx % 4 * 2) & 3;
                    const bool three = dxt1 && ends[0] <= ends[1];  // 3 colours and black (read as the middle one)
                    const double to = index < 2 ? index : three ? 0.5 : (index - 1) / 3.0;
                    c[0] = ((ends[0] >> 11) * (1 - to) + (ends[1] >> 11) * to) * 255 / 31;
                    c[1] = ((ends[0] >> 5 & 63) * (1 - to) + (ends[1] >> 5 & 63) * to) * 255 / 63;
                }
                else
                    c[0] = row[tx * 4 + 2], c[1] = row[tx * 4 + 1];
                for (int k = 0; k < 2; ++k)
                    sum[k] += c[k], squares[k] += c[k] * c[k];
                ++count;
            }
        normals->UnlockRect(0);
    }
    for (int k = 0; k < 2 && count; ++k)
        spread = (std::max)(spread, std::sqrt((std::max)(0.0, squares[k] / count - sum[k] / count * (sum[k] / count))));
    known = spread >= kRipplesLeast ? 1 : 0;
    normals->SetPrivateData(kRipplesData, &known, sizeof(known), 0);
    Log::Write("rivers: normal map %ux%u %s (variation %.1f of 255): %s", d.Width, d.Height,
               !count ? "can't be read" : known ? "has ripples" : "is flat", spread,
               known ? "the glint comes off its ripples" : "no glint (it would mirror the sun as one sheet)");
    return known != 0;
}

IDirect3DTexture9* Shadows::RiverFlow()
{
    if (m_riverFlow || m_riverFlowTried)
        return m_riverFlow;
    m_riverFlowTried = true;
    ULONG before = DeviceRefs(m_dev);
    D3DLOCKED_RECT lr;
    if (FAILED(m_dev->CreateTexture(kRiverFlowWidth, kRiverFlowHeight, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED,
                                    &m_riverFlow, nullptr)) ||
        FAILED(m_riverFlow->LockRect(0, &lr, nullptr, 0)))
    {
        if (m_riverFlow)
            m_riverFlow->Release();
        m_riverFlow = nullptr;
        Log::Write("rivers: making the flow map failed; their ripples stay still, and the glint falls on the banks too");
        return nullptr;
    }
    // RGBA bytes -> A8R8G8B8 (B, G, R, A in memory).
    for (unsigned y = 0; y < kRiverFlowHeight; ++y)
    {
        const unsigned char* from = g_riverFlow + y * kRiverFlowWidth * 4;
        unsigned char* to = static_cast<unsigned char*>(lr.pBits) + y * lr.Pitch;
        for (unsigned x = 0; x < kRiverFlowWidth; ++x)
        {
            to[x * 4 + 0] = from[x * 4 + 2];
            to[x * 4 + 1] = from[x * 4 + 1];
            to[x * 4 + 2] = from[x * 4 + 0];
            to[x * 4 + 3] = from[x * 4 + 3];
        }
    }
    m_riverFlow->UnlockRect(0);
    m_internalRefs += DeviceRefs(m_dev) - before;
    Log::Write("rivers: their ripples sway along the channels, %g texels each way (flow map %ux%u)", riverShimmer,
               kRiverFlowWidth, kRiverFlowHeight);
    return m_riverFlow;
}

namespace
{
const D3DSAMPLERSTATETYPE kShadowSamplerStates[8] = {
    D3DSAMP_ADDRESSU,  D3DSAMP_ADDRESSV,  D3DSAMP_ADDRESSW,    D3DSAMP_BORDERCOLOR,
    D3DSAMP_MAGFILTER, D3DSAMP_MINFILTER, D3DSAMP_MIPFILTER, D3DSAMP_SRGBTEXTURE};

// What the detail normal map's sampler (s7) copies from the detail texture's (s3).
const D3DSAMPLERSTATETYPE kDetailSamplerStates[9] = {
    D3DSAMP_ADDRESSU,  D3DSAMP_ADDRESSV,  D3DSAMP_MAGFILTER,     D3DSAMP_MINFILTER, D3DSAMP_MIPFILTER,
    D3DSAMP_MAXANISOTROPY, D3DSAMP_MIPMAPLODBIAS, D3DSAMP_MAXMIPLEVEL, D3DSAMP_SRGBTEXTURE};
// MixedCoastBlend's plots (s9): each texel as it is.
const D3DSAMPLERSTATETYPE kMixSamplerStates[6] = {D3DSAMP_ADDRESSU,  D3DSAMP_ADDRESSV,  D3DSAMP_MAGFILTER,
                                                  D3DSAMP_MINFILTER, D3DSAMP_MIPFILTER, D3DSAMP_SRGBTEXTURE};
const DWORD kMixSamplerValues[6] = {D3DTADDRESS_CLAMP, D3DTADDRESS_CLAMP, D3DTEXF_POINT, D3DTEXF_POINT, D3DTEXF_NONE,
                                    FALSE};
// The stamps' atlas (s11): clamped, filtered as the blend sheet (s0) is.
const D3DSAMPLERSTATETYPE kAtlasSamplerStates[5] = {D3DSAMP_MAGFILTER, D3DSAMP_MINFILTER, D3DSAMP_MIPFILTER,
                                                    D3DSAMP_MAXANISOTROPY, D3DSAMP_MIPMAPLODBIAS};

// Shadow texture sampler: bilinear, no mips, and outside the area BORDER = no shadow.
void SetShadowSampler(IDirect3DDevice9* dev, DWORD stage)
{
    const DWORD values[8] = {D3DTADDRESS_BORDER, D3DTADDRESS_BORDER, D3DTADDRESS_BORDER, kNoShadow,
                             D3DTEXF_LINEAR,     D3DTEXF_LINEAR,     D3DTEXF_NONE,       FALSE};
    for (int k = 0; k < 8; ++k)
        dev->SetSamplerState(stage, kShadowSamplerStates[k], values[k]);
}
}

void Shadows::BindSampler(IDirect3DDevice9* dev, DWORD stage)
{
    SetShadowSampler(dev, stage);
}

void Shadows::SetDetailNormals(bool lit)
{
    // c20: the detail texture's u and v directions on the ground; c21: map strength, strength of the normals made
    // from the detail texture's brightness, one texel in uv. s7: the map, filtered like the detail texture (s3).
    float c[8] = {1, 0, 0, -1, 0, 0, 0, 0};
    IDirect3DBaseTexture9* detail = nullptr;
    m_dev->GetTexture(3, &detail);
    DetailNormals::Use use;
    if (lit && detailNormals && detailNormals->enabled && detailAxes && detail)
    {
        use = detailNormals->For(detail);
        memcpy(c, detailAxes, 4 * sizeof(float));
        c[4] = use.normalMap ? g_config.detailNormalStrength : 0.0f;
        c[5] = use.normalMap ? 0.0f : g_config.detailBumpiness;
        c[6] = use.texel[0], c[7] = use.texel[1];
    }
    if (detail)
        detail->Release();
    m_dev->SetPixelShaderConstantF(20, c, 2);
    m_dev->SetTexture(7, use.normalMap);
    for (int k = 0; k < 9; ++k)
    {
        DWORD v = 0;
        m_dev->GetSamplerState(3, kDetailSamplerStates[k], &v);
        m_dev->SetSamplerState(7, kDetailSamplerStates[k], v);
    }
}

HRESULT Shadows::DrawShadowed(IDirect3DVertexShader9* vs, IDirect3DPixelShader9* ps,
                              const std::function<HRESULT()>& draw, bool terrain)
{
    // Our copies use the game's own constants and textures; they add VS c20-c23 (world -> shadow texture), PS c10
    // (darkness) and s4 (the shadow texture).
    IDirect3DVertexShader9* oldVs = nullptr;
    IDirect3DPixelShader9* oldPs = nullptr;
    IDirect3DBaseTexture9* oldTex = nullptr;
    float oldVsc[16], oldPsc[4], oldLight[32], oldHillGrid[4], oldDetail[8], oldSheet[36], oldShading[4];
    IDirect3DBaseTexture9 *oldMixMap = nullptr, *oldStampPlots = nullptr, *oldStampAtlas = nullptr, *oldFine = nullptr;
    float oldFineGrid[4];
    DWORD oldSamp8[8];
    IDirect3DBaseTexture9* oldCover = nullptr;
    float oldCoverConst[8];
    DWORD oldSamp12[8];
    DWORD oldSamp9[6], oldSamp10[6], oldSamp11[5], oldSamp11Address[3], oldBorder9 = 0, oldBorder10 = 0;
    IDirect3DBaseTexture9 *oldNormals = nullptr, *oldHills = nullptr, *oldDetailMap = nullptr;
    DWORD oldSamp5[8], oldSamp6[8], oldSamp7[9];
    DWORD oldSamp[8];
    m_dev->GetVertexShader(&oldVs);
    m_dev->GetPixelShader(&oldPs);
    m_dev->GetVertexShaderConstantF(20, oldVsc, 4);
    m_dev->GetPixelShaderConstantF(10, oldPsc, 1);
    if (terrain)
    {
        m_dev->GetPixelShaderConstantF(11, oldLight, 8);
        m_dev->GetTexture(5, &oldNormals);
        for (int k = 0; k < 8; ++k)
            m_dev->GetSamplerState(5, kShadowSamplerStates[k], &oldSamp5[k]);
        m_dev->GetPixelShaderConstantF(20, oldDetail, 2);
        m_dev->GetPixelShaderConstantF(22, oldShading, 1);
        m_dev->GetTexture(7, &oldDetailMap);
        for (int k = 0; k < 9; ++k)
            m_dev->GetSamplerState(7, kDetailSamplerStates[k], &oldSamp7[k]);
    }
    else
        m_dev->GetPixelShaderConstantF(11, oldHillGrid, 1);
    m_dev->GetTexture(6, &oldHills);
    for (int k = 0; k < 8; ++k)
        m_dev->GetSamplerState(6, kShadowSamplerStates[k], &oldSamp6[k]);
    m_dev->GetTexture(4, &oldTex);
    for (int k = 0; k < 8; ++k)
        m_dev->GetSamplerState(4, kShadowSamplerStates[k], &oldSamp[k]);

    m_dev->SetVertexShader(vs);
    m_dev->SetPixelShader(ps);
    m_dev->SetVertexShaderConstantF(20, m_prevShadowTex, 4);
    // Shadows off (terrain drawn here only for the lighting): darkness 0, so the shadow texture doesn't matter.
    // w: the terrain's [lighting] TerrainLeastLight, while our lighting is on.
    const bool shadowed = enabled && m_havePrev;
    const float shadow[4] = {shadowed ? g_config.shadowDarkness * darknessScale : 0.0f, 0, shadowed ? 1.0f : 0.0f,
                             terrain && terrainLight ? g_config.terrainLeastLight : 0.0f};
    m_dev->SetPixelShaderConstantF(10, shadow, 1);
    if (terrain)
    {
        float light[32] = {};
        if (terrainLight)
            memcpy(light, terrainLight, sizeof(light));
        if (!terrainNormals)
            light[30] = 0;  // no normal map (yet): no per-pixel change
        if (terrainGrid[0] > 0)
            light[28] = terrainGrid[0], light[29] = terrainGrid[1];
        light[31] = shadowed && hillShadows ? 1.0f : 0.0f;
        m_dev->SetPixelShaderConstantF(11, light, 8);  // c15.x = 0: lightmap as baked
        // TerrainShading: only with our lighting (the lightmap is used as baked without it)
        const float shade[4] = {terrainLight ? shading[0] : 0.0f, terrainLight ? shading[1] : 0.0f, shading[2], 0};
        m_dev->SetPixelShaderConstantF(22, shade, 1);
        const float hill[4] = {hillGrid[0], hillGrid[1], hillGrid[2], 0};
        m_dev->SetPixelShaderConstantF(19, hill, 1);
        // Normal map: bilinear, wrapping like the map; no mips.
        m_dev->SetTexture(5, terrainNormals);
        const DWORD values[8] = {D3DTADDRESS_WRAP, D3DTADDRESS_WRAP, D3DTADDRESS_WRAP, 0,
                                 D3DTEXF_LINEAR,   D3DTEXF_LINEAR,   D3DTEXF_NONE,     FALSE};
        for (int k = 0; k < 8; ++k)
            m_dev->SetSamplerState(5, kShadowSamplerStates[k], values[k]);
        SetDetailNormals(terrainLight != nullptr);
        if (m_sheetPass)
        {
            // The sheet's size and the clamp (c23); TerrainDebug 4's flat colour (c24); MixedCoastBlend's layer, plot
            // mapping and map size (c25-c27) and the plots (s9, point sampled, clamped); the plot stamps' paintings: the
            // atlas's cells, plot mapping, map size and this layer (c28-c31), each plot's cell (s10, as s9) and the atlas
            // (s11).
            m_dev->GetTexture(9, &oldMixMap);
            m_dev->GetTexture(10, &oldStampPlots);
            m_dev->GetTexture(11, &oldStampAtlas);
            m_dev->GetPixelShaderConstantF(23, oldSheet, 9);
            for (int k = 0; k < 6; ++k)
            {
                m_dev->GetSamplerState(9, kMixSamplerStates[k], &oldSamp9[k]);
                m_dev->SetSamplerState(9, kMixSamplerStates[k], kMixSamplerValues[k]);
                m_dev->GetSamplerState(10, kMixSamplerStates[k], &oldSamp10[k]);
                m_dev->SetSamplerState(10, kMixSamplerStates[k], kMixSamplerValues[k]);
            }
            for (int k = 0; k < 5; ++k)
            {
                DWORD v = 0;
                m_dev->GetSamplerState(11, kAtlasSamplerStates[k], &oldSamp11[k]);
                m_dev->GetSamplerState(0, kAtlasSamplerStates[k], &v);
                m_dev->SetSamplerState(11, kAtlasSamplerStates[k], v);
            }
            m_dev->GetSamplerState(9, D3DSAMP_BORDERCOLOR, &oldBorder9);
            m_dev->GetSamplerState(10, D3DSAMP_BORDERCOLOR, &oldBorder10);
            m_dev->SetSamplerState(9, D3DSAMP_ADDRESSU, D3DTADDRESS_BORDER);  // off the map: water
            m_dev->SetSamplerState(9, D3DSAMP_ADDRESSV, D3DTADDRESS_BORDER);
            m_dev->SetSamplerState(9, D3DSAMP_BORDERCOLOR, 0x0000FF00);
            m_dev->SetSamplerState(10, D3DSAMP_ADDRESSU, D3DTADDRESS_BORDER);  // off the map: no stamp
            m_dev->SetSamplerState(10, D3DSAMP_ADDRESSV, D3DTADDRESS_BORDER);
            m_dev->SetSamplerState(10, D3DSAMP_BORDERCOLOR, 0);
            m_dev->GetSamplerState(11, D3DSAMP_ADDRESSU, &oldSamp11Address[0]);
            m_dev->GetSamplerState(11, D3DSAMP_ADDRESSV, &oldSamp11Address[1]);
            m_dev->GetSamplerState(11, D3DSAMP_SRGBTEXTURE, &oldSamp11Address[2]);
            m_dev->SetSamplerState(11, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
            m_dev->SetSamplerState(11, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
            m_dev->SetSamplerState(11, D3DSAMP_SRGBTEXTURE, FALSE);
            m_dev->SetTexture(9, m_mix[3] > 0 ? m_mixTex : nullptr);
            m_dev->SetTexture(10, m_stamp[3] > 0 ? m_stampPlots : nullptr);
            m_dev->SetTexture(11, m_stamp[3] > 0 ? m_stampAtlas : nullptr);
            const float sheet[8] = {m_sheet[0], m_sheet[1], m_sheet[2], m_sheet[3],
                                    debugFlat[0], debugFlat[1], debugFlat[2], debugFlat[3]};
            m_dev->SetPixelShaderConstantF(23, sheet, 2);
            m_dev->SetPixelShaderConstantF(25, m_mix, 3);
            m_dev->SetPixelShaderConstantF(28, m_stamp, 4);
            // TerrainShading fine's normal map (s8: bilinear, wrapping, no mips) and its mapping (c32)
            m_dev->GetTexture(8, &oldFine);
            m_dev->GetPixelShaderConstantF(32, oldFineGrid, 1);
            for (int k = 0; k < 8; ++k)
                m_dev->GetSamplerState(8, kShadowSamplerStates[k], &oldSamp8[k]);
            const bool fineOn = terrainLight && fineNormals;
            m_dev->SetTexture(8, fineOn ? fineNormals : nullptr);
            const DWORD fineSamp[8] = {D3DTADDRESS_WRAP, D3DTADDRESS_WRAP, D3DTADDRESS_WRAP, 0,
                                       D3DTEXF_LINEAR,   D3DTEXF_LINEAR,   D3DTEXF_NONE,     FALSE};
            for (int k = 0; k < 8; ++k)
                m_dev->SetSamplerState(8, kShadowSamplerStates[k], fineSamp[k]);
            const float fineGridOn[4] = {fineGrid[0], fineGrid[1], fineGrid[2], fineOn ? 1.0f : 0.0f};
            m_dev->SetPixelShaderConstantF(32, fineGridOn, 1);
            // JigsawPiecesNPaint's coverage (s12: bilinear, wrapping as the map does, no mips) and c33-c34
            m_dev->GetTexture(12, &oldCover);
            m_dev->GetPixelShaderConstantF(33, oldCoverConst, 2);
            for (int k = 0; k < 8; ++k)
                m_dev->GetSamplerState(12, kShadowSamplerStates[k], &oldSamp12[k]);
            const bool coverOn = m_cover[0] + m_cover[1] + m_cover[2] + m_cover[3] > 0;
            m_dev->SetTexture(12, coverOn ? m_coverTex : nullptr);
            const DWORD coverSamp[8] = {m_coverWrap[0] ? DWORD(D3DTADDRESS_WRAP) : DWORD(D3DTADDRESS_CLAMP),
                                        m_coverWrap[1] ? DWORD(D3DTADDRESS_WRAP) : DWORD(D3DTADDRESS_CLAMP),
                                        D3DTADDRESS_CLAMP, 0, D3DTEXF_LINEAR, D3DTEXF_LINEAR, D3DTEXF_NONE, FALSE};
            for (int k = 0; k < 8; ++k)
                m_dev->SetSamplerState(12, kShadowSamplerStates[k], coverSamp[k]);
            m_dev->SetPixelShaderConstantF(33, m_cover, 2);
        }
    }
    else
    {
        const float grid[4] = {hillGrid[0], hillGrid[1], hillGrid[2], shadowed && hillShadows ? 1.0f : 0.0f};
        m_dev->SetPixelShaderConstantF(11, grid, 1);
    }
    {
        // Hill shadow mask: bilinear, no mips; outside the ground it covers, no shadow (border: alpha 0, white).
        m_dev->SetTexture(6, shadowed ? hillShadows : nullptr);
        const DWORD values[8] = {D3DTADDRESS_BORDER, D3DTADDRESS_BORDER, D3DTADDRESS_BORDER, 0x00FFFFFF,
                                 D3DTEXF_LINEAR,     D3DTEXF_LINEAR,     D3DTEXF_NONE,       FALSE};
        for (int k = 0; k < 8; ++k)
            m_dev->SetSamplerState(6, kShadowSamplerStates[k], values[k]);
    }
    m_dev->SetTexture(4, shadowed ? m_lit : nullptr);
    SetShadowSampler(m_dev, 4);

    HRESULT hr = draw();

    m_dev->SetVertexShader(oldVs);
    m_dev->SetPixelShader(oldPs);
    m_dev->SetVertexShaderConstantF(20, oldVsc, 4);
    m_dev->SetPixelShaderConstantF(10, oldPsc, 1);
    if (terrain)
    {
        m_dev->SetPixelShaderConstantF(11, oldLight, 8);
        m_dev->SetTexture(5, oldNormals);
        for (int k = 0; k < 8; ++k)
            m_dev->SetSamplerState(5, kShadowSamplerStates[k], oldSamp5[k]);
        if (oldNormals)
            oldNormals->Release();
        m_dev->SetPixelShaderConstantF(20, oldDetail, 2);
        m_dev->SetPixelShaderConstantF(22, oldShading, 1);
        m_dev->SetTexture(7, oldDetailMap);
        for (int k = 0; k < 9; ++k)
            m_dev->SetSamplerState(7, kDetailSamplerStates[k], oldSamp7[k]);
        if (oldDetailMap)
            oldDetailMap->Release();
        if (m_sheetPass)
        {
            m_dev->SetTexture(9, oldMixMap);
            m_dev->SetTexture(10, oldStampPlots);
            m_dev->SetTexture(11, oldStampAtlas);
            m_dev->SetPixelShaderConstantF(23, oldSheet, 9);
            m_dev->SetTexture(8, oldFine);
            m_dev->SetPixelShaderConstantF(32, oldFineGrid, 1);
            for (int k = 0; k < 8; ++k)
                m_dev->SetSamplerState(8, kShadowSamplerStates[k], oldSamp8[k]);
            if (oldFine)
                oldFine->Release();
            m_dev->SetTexture(12, oldCover);
            m_dev->SetPixelShaderConstantF(33, oldCoverConst, 2);
            for (int k = 0; k < 8; ++k)
                m_dev->SetSamplerState(12, kShadowSamplerStates[k], oldSamp12[k]);
            if (oldCover)
                oldCover->Release();
            for (int k = 0; k < 6; ++k)
            {
                m_dev->SetSamplerState(9, kMixSamplerStates[k], oldSamp9[k]);
                m_dev->SetSamplerState(10, kMixSamplerStates[k], oldSamp10[k]);
            }
            m_dev->SetSamplerState(9, D3DSAMP_BORDERCOLOR, oldBorder9);
            m_dev->SetSamplerState(10, D3DSAMP_BORDERCOLOR, oldBorder10);
            for (int k = 0; k < 5; ++k)
                m_dev->SetSamplerState(11, kAtlasSamplerStates[k], oldSamp11[k]);
            m_dev->SetSamplerState(11, D3DSAMP_ADDRESSU, oldSamp11Address[0]);
            m_dev->SetSamplerState(11, D3DSAMP_ADDRESSV, oldSamp11Address[1]);
            m_dev->SetSamplerState(11, D3DSAMP_SRGBTEXTURE, oldSamp11Address[2]);
            if (oldMixMap)
                oldMixMap->Release();
            if (oldStampPlots)
                oldStampPlots->Release();
            if (oldStampAtlas)
                oldStampAtlas->Release();
        }
    }
    else
        m_dev->SetPixelShaderConstantF(11, oldHillGrid, 1);
    m_dev->SetTexture(6, oldHills);
    for (int k = 0; k < 8; ++k)
        m_dev->SetSamplerState(6, kShadowSamplerStates[k], oldSamp6[k]);
    if (oldHills)
        oldHills->Release();
    m_dev->SetTexture(4, oldTex);
    for (int k = 0; k < 8; ++k)
        m_dev->SetSamplerState(4, kShadowSamplerStates[k], oldSamp[k]);
    for (IUnknown* o : {static_cast<IUnknown*>(oldVs), static_cast<IUnknown*>(oldPs), static_cast<IUnknown*>(oldTex)})
        if (o)
            o->Release();
    return hr;
}

bool Shadows::ShadeWater(const std::function<HRESULT()>& draw)
{
    if (!enabled || !m_havePrev || g_config.waterShadow <= 0 || !TargetIsBackBuffer() || !EnsureShaders())
        return false;
    // Save what we change.
    IDirect3DVertexShader9* oldVs = nullptr;
    IDirect3DPixelShader9* oldPs = nullptr;
    m_dev->GetVertexShader(&oldVs);
    m_dev->GetPixelShader(&oldPs);
    float oldVsc[16], oldPsc[4];
    m_dev->GetVertexShaderConstantF(20, oldVsc, 4);
    m_dev->GetPixelShaderConstantF(0, oldPsc, 1);
    IDirect3DBaseTexture9* oldTex = nullptr;
    m_dev->GetTexture(0, &oldTex);
    DWORD oldSamp[8];
    for (int k = 0; k < 8; ++k)
        m_dev->GetSamplerState(0, kShadowSamplerStates[k], &oldSamp[k]);
    const D3DRENDERSTATETYPE states[] = {D3DRS_ALPHABLENDENABLE, D3DRS_SRCBLEND,         D3DRS_DESTBLEND,
                                         D3DRS_BLENDOP,          D3DRS_ZWRITEENABLE,     D3DRS_ZFUNC,
                                         D3DRS_ALPHATESTENABLE,  D3DRS_COLORWRITEENABLE, D3DRS_FOGENABLE,
                                         D3DRS_SRGBWRITEENABLE,  D3DRS_SEPARATEALPHABLENDENABLE};
    DWORD oldStates[sizeof(states) / sizeof(states[0])];
    for (size_t k = 0; k < sizeof(states) / sizeof(states[0]); ++k)
        m_dev->GetRenderState(states[k], &oldStates[k]);

    // Screen x light factor: the water as drawn, and what shows through it, darkened where the shadow lies.
    m_dev->SetVertexShader(m_waterVs);
    m_dev->SetPixelShader(m_waterPs);
    m_dev->SetVertexShaderConstantF(20, m_prevShadowTex, 4);
    const float strength[4] = {(std::min)(1.0f, g_config.waterShadow), 0, 0, 0};
    m_dev->SetPixelShaderConstantF(0, strength, 1);
    m_dev->SetTexture(0, m_lit);
    SetShadowSampler(m_dev, 0);
    m_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    m_dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ZERO);
    m_dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_SRCCOLOR);
    m_dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
    m_dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    m_dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);  // the same surface again
    m_dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    m_dev->SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN |
                                                      D3DCOLORWRITEENABLE_BLUE);
    m_dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    m_dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    m_dev->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
    draw();

    for (size_t k = 0; k < sizeof(states) / sizeof(states[0]); ++k)
        m_dev->SetRenderState(states[k], oldStates[k]);
    m_dev->SetTexture(0, oldTex);
    if (oldTex)
        oldTex->Release();
    for (int k = 0; k < 8; ++k)
        m_dev->SetSamplerState(0, kShadowSamplerStates[k], oldSamp[k]);
    m_dev->SetVertexShaderConstantF(20, oldVsc, 4);
    m_dev->SetPixelShaderConstantF(0, oldPsc, 1);
    m_dev->SetVertexShader(oldVs);
    m_dev->SetPixelShader(oldPs);
    if (oldVs)
        oldVs->Release();
    if (oldPs)
        oldPs->Release();
    return true;
}

bool Shadows::DrawDecal(const std::function<HRESULT()>& draw, HRESULT& hr)
{
    // Fixed-function ground decals (roads, river foam): blended, no depth writes, no skinning. Shadows only before the
    // frame's first unit (BtS draws its ground decals right after the terrain): units' own parts are never darkened
    // this way, since their own coverage would shadow them.
    const bool shade = enabled && m_havePrev && !m_haveAnchor && m_lit;
    DWORD lighting = TRUE;
    m_dev->GetRenderState(D3DRS_LIGHTING, &lighting);
    const bool light = decalLight && !lighting;  // lit ones (paved roads) already get the light through its lights
    if (!shade && !light)
        return false;
    IDirect3DPixelShader9* ps = nullptr;
    m_dev->GetPixelShader(&ps);
    if (ps)
    {
        ps->Release();
        return false;
    }
    DWORD vblend = 0, ztest = 0, zwrite = 0, ablend = 0, src = 0, dst = 0, fvf = 0;
    m_dev->GetRenderState(D3DRS_VERTEXBLEND, &vblend);
    m_dev->GetRenderState(D3DRS_ZENABLE, &ztest);
    m_dev->GetRenderState(D3DRS_ZWRITEENABLE, &zwrite);
    m_dev->GetRenderState(D3DRS_ALPHABLENDENABLE, &ablend);
    m_dev->GetRenderState(D3DRS_SRCBLEND, &src);
    m_dev->GetRenderState(D3DRS_DESTBLEND, &dst);
    m_dev->GetFVF(&fvf);
    // Alpha-blended (roads) or additive (river foam: ONE/ONE); either way the sunlit colour scales with the light.
    bool blendOk = (src == D3DBLEND_SRCALPHA || src == D3DBLEND_ONE) &&
                   (dst == D3DBLEND_INVSRCALPHA || dst == D3DBLEND_ONE);
    // Depth-tested, as everything lying on the terrain is. BtS's plot symbols (the yield icons in the city screen and
    // with yields shown: Symbols.fx) are otherwise drawn just like roads, fog of war included, but over everything
    // with the depth test off: interface, not ground.
    if (vblend != D3DVBF_DISABLE || !ztest || zwrite || !ablend || !blendOk ||
        (fvf & D3DFVF_POSITION_MASK) != D3DFVF_XYZ || !TargetIsBackBuffer())
        return false;

    // From the first unused texture stage on: the shadow (multiplying by the shadow texture's light factor, its
    // colour channels; coordinates generated from the camera-space position, texture matrix = VIEW^-1 x (world ->
    // shadow uv)), the change of light, the hill shadows.
    if (!m_maxStages)
    {
        D3DCAPS9 caps = {};
        m_dev->GetDeviceCaps(&caps);
        m_maxStages = (std::min)((std::min)(caps.MaxTextureBlendStages, caps.MaxSimultaneousTextures), DWORD(8));
    }
    DWORD stage = 0;
    for (DWORD op = 0; stage < m_maxStages; ++stage)
        if (SUCCEEDED(m_dev->GetTextureStageState(stage, D3DTSS_COLOROP, &op)) && op == D3DTOP_DISABLE)
            break;
    if (stage >= m_maxStages)
        return false;
    // Part of the world (roads on stage 1, river foam on stage 2); interface overlays stay as they are.
    if (!SamplesFogOfWar(stage))
        return false;
    D3DMATRIX view;
    float invView[16], texMat[16], hillMat[16] = {};
    const bool shadow = shade && SUCCEEDED(m_dev->GetTransform(D3DTS_VIEW, &view)) && mat::Invert(&view._11, invView);
    if (shadow)
    {
        float shadowRows[16];
        for (int i = 0; i < 4; ++i)
            for (int j = 0; j < 4; ++j)
                shadowRows[i * 4 + j] = m_prevShadowTex[j * 4 + i];  // row-vector form
        mat::Mul(invView, shadowRows, texMat);
    }
    // Hill shadows: same coordinates generation, matrix VIEW^-1 x (world xy -> grid uv), the mask's colour = its
    // light factor.
    const bool hill = shadow && hillShadows && hillGrid[0] > 0;
    if (hill)
    {
        float grid[16] = {};
        grid[0] = grid[5] = hillGrid[0];  // u = x * scale + x offset, v = y * scale + y offset (row-vector form)
        grid[12] = hillGrid[1], grid[13] = hillGrid[2];
        grid[15] = 1;
        mat::Mul(invView, grid, hillMat);
    }
    // The stages to add, as many as there's room for.
    enum Role { kShadow, kLight, kHill };
    Role roles[3] = {};
    DWORD used = 0;
    if (shadow)
        roles[used++] = kShadow;
    if (light && stage + used < m_maxStages)
        roles[used++] = kLight;
    if (hill && stage + used < m_maxStages)
        roles[used++] = kHill;
    if (!used)
        return false;

    // Save what the stages we use (and the one after, which we disable) had.
    const D3DTEXTURESTAGESTATETYPE states[9] = {D3DTSS_COLOROP,   D3DTSS_COLORARG1,     D3DTSS_COLORARG2,
                                                D3DTSS_ALPHAOP,   D3DTSS_ALPHAARG1,     D3DTSS_TEXCOORDINDEX,
                                                D3DTSS_RESULTARG, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTSS_ALPHAARG2};
    struct SavedStage
    {
        DWORD state[9], sampler[8];
        D3DMATRIX matrix;
        IDirect3DBaseTexture9* texture;
    } saved[3] = {};
    DWORD oldNextColor = D3DTOP_DISABLE, oldNextAlpha = D3DTOP_DISABLE, oldFactor = 0;
    const bool next = stage + used < 8;
    for (DWORD u = 0; u < used; ++u)
    {
        SavedStage& sv = saved[u];
        for (int k = 0; k < 9; ++k)
            m_dev->GetTextureStageState(stage + u, states[k], &sv.state[k]);
        for (int k = 0; k < 8; ++k)
            m_dev->GetSamplerState(stage + u, kShadowSamplerStates[k], &sv.sampler[k]);
        m_dev->GetTransform(static_cast<D3DTRANSFORMSTATETYPE>(D3DTS_TEXTURE0 + stage + u), &sv.matrix);
        m_dev->GetTexture(stage + u, &sv.texture);
    }
    if (next)
    {
        m_dev->GetTextureStageState(stage + used, D3DTSS_COLOROP, &oldNextColor);
        m_dev->GetTextureStageState(stage + used, D3DTSS_ALPHAOP, &oldNextAlpha);
    }
    m_dev->GetRenderState(D3DRS_TEXTUREFACTOR, &oldFactor);

    auto multiply = [&](DWORD st, IDirect3DBaseTexture9* tex, const float* matrix) {
        m_dev->SetTexture(st, tex);
        m_dev->SetTransform(static_cast<D3DTRANSFORMSTATETYPE>(D3DTS_TEXTURE0 + st),
                            reinterpret_cast<const D3DMATRIX*>(matrix));
        m_dev->SetTextureStageState(st, D3DTSS_COLOROP, D3DTOP_MODULATE);
        m_dev->SetTextureStageState(st, D3DTSS_COLORARG1, D3DTA_TEXTURE);
        m_dev->SetTextureStageState(st, D3DTSS_COLORARG2, D3DTA_CURRENT);
        m_dev->SetTextureStageState(st, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
        m_dev->SetTextureStageState(st, D3DTSS_ALPHAARG1, D3DTA_CURRENT);
        m_dev->SetTextureStageState(st, D3DTSS_ALPHAARG2, D3DTA_CURRENT);
        m_dev->SetTextureStageState(st, D3DTSS_TEXCOORDINDEX, D3DTSS_TCI_CAMERASPACEPOSITION);
        m_dev->SetTextureStageState(st, D3DTSS_RESULTARG, D3DTA_CURRENT);
        m_dev->SetTextureStageState(st, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_COUNT2);
        SetShadowSampler(m_dev, st);  // outside the area the texture covers: no shadow
    };
    for (DWORD u = 0; u < used; ++u)
    {
        const DWORD st = stage + u;
        if (roles[u] == kShadow)
            multiply(st, m_lit, texMat);
        else if (roles[u] == kHill)
            multiply(st, hillShadows, hillMat);
        else
        {
            // The change of light: current x 2 x (factor / 2), so it can brighten too (up to 2).
            auto half = [](float v) { return static_cast<DWORD>((std::min)(255.0f, v * 127.5f + 0.5f)); };
            m_dev->SetRenderState(D3DRS_TEXTUREFACTOR,
                                  D3DCOLOR_ARGB(255, half(decalLight[0]), half(decalLight[1]), half(decalLight[2])));
            m_dev->SetTexture(st, nullptr);
            m_dev->SetTextureStageState(st, D3DTSS_COLOROP, D3DTOP_MODULATE2X);
            m_dev->SetTextureStageState(st, D3DTSS_COLORARG1, D3DTA_TFACTOR);
            m_dev->SetTextureStageState(st, D3DTSS_COLORARG2, D3DTA_CURRENT);
            m_dev->SetTextureStageState(st, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
            m_dev->SetTextureStageState(st, D3DTSS_ALPHAARG1, D3DTA_CURRENT);
            m_dev->SetTextureStageState(st, D3DTSS_ALPHAARG2, D3DTA_CURRENT);
            m_dev->SetTextureStageState(st, D3DTSS_RESULTARG, D3DTA_CURRENT);
            m_dev->SetTextureStageState(st, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
        }
    }
    if (next)
    {
        m_dev->SetTextureStageState(stage + used, D3DTSS_COLOROP, D3DTOP_DISABLE);
        m_dev->SetTextureStageState(stage + used, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    }

    hr = draw();

    for (DWORD u = 0; u < used; ++u)
    {
        SavedStage& sv = saved[u];
        for (int k = 0; k < 9; ++k)
            m_dev->SetTextureStageState(stage + u, states[k], sv.state[k]);
        for (int k = 0; k < 8; ++k)
            m_dev->SetSamplerState(stage + u, kShadowSamplerStates[k], sv.sampler[k]);
        m_dev->SetTransform(static_cast<D3DTRANSFORMSTATETYPE>(D3DTS_TEXTURE0 + stage + u), &sv.matrix);
        m_dev->SetTexture(stage + u, sv.texture);
        if (sv.texture)
            sv.texture->Release();
    }
    if (next)
    {
        m_dev->SetTextureStageState(stage + used, D3DTSS_COLOROP, oldNextColor);
        m_dev->SetTextureStageState(stage + used, D3DTSS_ALPHAOP, oldNextAlpha);
    }
    m_dev->SetRenderState(D3DRS_TEXTUREFACTOR, oldFactor);
    ++m_frameReceivers;
    return true;
}

bool Shadows::AfterDraw(const ShaderInfo* vs, bool fixedFunction, const std::function<void()>& redraw)
{
    if (!enabled)
        return false;
    bool unit = vs && vs->viewProj >= 0 && vs->worldBones >= 0;
    bool tree = vs && vs->tree;
    bool ffSkinned = false, rigid = false, building = false;
    if (!vs && fixedFunction)
    {
        DWORD blend = D3DVBF_DISABLE, fvf = 0;
        m_dev->GetRenderState(D3DRS_VERTEXBLEND, &blend);
        m_dev->GetFVF(&fvf);
        bool unitPart = blend == D3DVBF_DISABLE && RigidUnitPart(fvf);
        building = blend == D3DVBF_DISABLE && !unitPart && BuildingPart(fvf);
        rigid = unitPart || building;
        ffSkinned = blend != D3DVBF_DISABLE ? SkinnedLitFvf(fvf) : rigid;
    }
    if (!unit && !tree && !ffSkinned)
        return false;
    if (NoShadowTexture())
        return false;
    if (!TargetIsBackBuffer())
        return false;  // e.g. the HUD unit portrait
    if (!m_frameSetup)
    {
        float vp[16];
        if (!MainViewProj(vs, ffSkinned, vp))
            return false;
        SetupFrame(vp);
        if (!m_frameSetup)
            return false;
    }

    SavedTarget saved;
    saved.Save(m_dev);
    DWORD oldStates[sizeof(kCasterStates) / sizeof(kCasterStates[0])];
    for (size_t k = 0; k < sizeof(kCasterStates) / sizeof(kCasterStates[0]); ++k)
        m_dev->GetRenderState(kCasterStates[k], &oldStates[k]);

    m_dev->SetRenderTarget(0, CastTarget());
    // Each sample of a multisampled coverage on its own ([shadows] Antialias): edges come out partly covered.
    m_dev->SetRenderState(D3DRS_MULTISAMPLEANTIALIAS, TRUE);
    m_dev->SetRenderState(D3DRS_MULTISAMPLEMASK, 0xFFFFFFFF);
    // Tested against the terrain's depth from the sun (DrawSunDepth) when this frame's terrain is in it: what the
    // terrain hides from the sun (a forest beyond a peak) casts nothing. The coverage has no depth of its own, so it
    // would otherwise land on the sunlit slope in front.
    const bool depthTest = m_sunDepth && m_sunDepthDrawn;
    m_dev->SetDepthStencilSurface(depthTest ? m_sunDepth : nullptr);
    m_dev->SetRenderState(D3DRS_ZENABLE, depthTest ? D3DZB_TRUE : D3DZB_FALSE);
    m_dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
    m_dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    {
        // Units and trees (their feet and trunks on slopes) pulled towards the sun by what the terrain's push was cut
        // by for buildings (kStaticSunDepthBias): their test is as it always was. Buildings and features: none.
        const float pull = building || !CasterDepthBias() ? 0.0f
                                                          : -(kSunDepthBias - kStaticSunDepthBias) / (2.0f * kDepthRange);
        const float none = 0.0f;
        DWORD pullBits, noneBits;
        memcpy(&pullBits, &pull, 4);
        memcpy(&noneBits, &none, 4);
        m_dev->SetRenderState(D3DRS_DEPTHBIAS, pullBits);
        m_dev->SetRenderState(D3DRS_SLOPESCALEDEPTHBIAS, noneBits);
    }
    m_dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    m_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    m_dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
    m_dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
    m_dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_MAX);  // coverage = the most opaque caster at each texel
    m_dev->SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_ALPHA);
    m_dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
    m_dev->SetRenderState(D3DRS_CLIPPLANEENABLE, 0);
    m_dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    m_dev->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
    m_dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    m_dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);

    if (unit)
    {
        // Swap in the sun camera.
        UINT reg = static_cast<UINT>(vs->viewProj);
        float old[16], sun[16];
        m_dev->GetVertexShaderConstantF(reg, old, 4);
        if (Camera::UnitViewProj(m_dev, *vs, m_lightVP, sun))
        {
            m_dev->SetVertexShaderConstantF(reg, sun, 4);
            // Only what's above the water (waterDrawn) and the ground, as for the trees' ground below.
            float inv[16], oldPlane[4];
            const float bottom = (std::max)(waterDrawn ? waterHeight : -1e30f, unitGround);
            const bool clip = bottom > -1e30f && mat::Invert(m_lightVP, inv);
            if (clip)
            {
                const float p[4] = {0, 0, 1, -bottom};
                float plane[4];
                for (int c = 0; c < 4; ++c)
                    plane[c] = inv[c] * p[0] + inv[4 + c] * p[1] + inv[8 + c] * p[2] + inv[12 + c] * p[3];
                m_dev->GetClipPlane(0, oldPlane);
                m_dev->SetClipPlane(0, plane);
                m_dev->SetRenderState(D3DRS_CLIPPLANEENABLE, D3DCLIPPLANE0);
            }
            redraw();
            if (clip)
                m_dev->SetClipPlane(0, oldPlane);
            m_dev->SetVertexShaderConstantF(reg, old, 4);
        }
    }
    else if (tree)
    {
        // Trees: WorldViewProj = sun camera * World.
        UINT wvpReg = static_cast<UINT>(vs->Reg("WorldViewProj", 2)), worldReg = static_cast<UINT>(vs->Reg("World", 2));
        float old[16], rows[12], world[16], wvp[16];
        m_dev->GetVertexShaderConstantF(wvpReg, old, 4);
        m_dev->GetVertexShaderConstantF(worldReg, rows, 3);
        WorldFromRows(rows, world);
        mat::Mul(m_lightVP, world, wvp);
        m_dev->SetVertexShaderConstantF(wvpReg, wvp, 4);
        // BtS shows and hides trees by sliding them up out of the ground and down into it. The coverage has no depth,
        // so a tree's underground part would still cast, and its shadow would slide across the ground: clip the
        // redraw at the ground (clip planes are in clip space with a vertex shader: the world plane z >= ground,
        // through the inverse of the sun camera).
        float ground = 0, inv[16], oldPlane[4];
        const bool clip = TreeGround(*vs, world, ground) && mat::Invert(m_lightVP, inv);
        if (clip)
        {
            const float p[4] = {0, 0, 1, -(ground - 2.0f)};
            float plane[4];
            for (int c = 0; c < 4; ++c)
                plane[c] = inv[c] * p[0] + inv[4 + c] * p[1] + inv[8 + c] * p[2] + inv[12 + c] * p[3];
            m_dev->GetClipPlane(0, oldPlane);
            m_dev->SetClipPlane(0, plane);
            m_dev->SetRenderState(D3DRS_CLIPPLANEENABLE, D3DCLIPPLANE0);
        }
        redraw();
        if (clip)
            m_dev->SetClipPlane(0, oldPlane);
        m_dev->SetVertexShaderConstantF(wvpReg, old, 4);
    }
    else
    {
        // Fixed-function skinning: VIEW = identity, PROJECTION = the sun camera (row-vector form = transpose).
        // Buildings and units' rigid parts: only what's above the ground. BtS sinks building models partly into the
        // ground (no gaps on slopes); hidden by the terrain on screen, but the coverage texture has no depth, so
        // those foundations would shade the ground on the building's sunward side. A building's base is its origin;
        // a weapon's origin is the hand holding it (the club hangs below it), so its ground is its unit's blob.
        // Skinned meshes (ships' parts, sea resources): only what's above the water (waterDrawn) and the ground.
        float oldPlane[4];
        m_dev->GetClipPlane(0, oldPlane);
        D3DMATRIX world;
        float bottom = waterDrawn ? waterHeight : -1e30f;
        if (rigid && SUCCEEDED(m_dev->GetTransform(D3DTS_WORLD, &world)))
            bottom = (std::max)(bottom, (building ? world._43 : m_anchor[2]) - 2.0f);
        if (!rigid)
            bottom = (std::max)(bottom, unitGround);
        if (bottom > -1e30f)
        {
            const float plane[4] = {0, 0, 1, -bottom};  // world z >= bottom (fixed function: world space)
            m_dev->SetClipPlane(0, plane);
            m_dev->SetRenderState(D3DRS_CLIPPLANEENABLE, D3DCLIPPLANE0);
        }
        // Buildings' coverage goes into red (their own darkness, BuildingDarkness): one more texture stage copies the
        // final alpha into the colour, written to red only. Without a free stage they fall back to alpha.
        DWORD extra = 8, oldExtra[6] = {}, oldAfter[2] = {};
        IDirect3DBaseTexture9* oldExtraTex = nullptr;
        const D3DTEXTURESTAGESTATETYPE extraStates[6] = {D3DTSS_COLOROP, D3DTSS_COLORARG1, D3DTSS_ALPHAOP,
                                                         D3DTSS_ALPHAARG1, D3DTSS_RESULTARG, D3DTSS_COLORARG2};
        if (building)
        {
            if (!m_maxStages)
            {
                D3DCAPS9 caps = {};
                m_dev->GetDeviceCaps(&caps);
                m_maxStages = (std::min)((std::min)(caps.MaxTextureBlendStages, caps.MaxSimultaneousTextures), DWORD(8));
            }
            for (DWORD st = 0, op = 0; st < m_maxStages; ++st)
                if (SUCCEEDED(m_dev->GetTextureStageState(st, D3DTSS_COLOROP, &op)) && op == D3DTOP_DISABLE)
                {
                    extra = st;
                    break;
                }
            if (extra < m_maxStages)
            {
                for (int k = 0; k < 6; ++k)
                    m_dev->GetTextureStageState(extra, extraStates[k], &oldExtra[k]);
                m_dev->GetTexture(extra, &oldExtraTex);
                if (extra + 1 < 8)
                {
                    m_dev->GetTextureStageState(extra + 1, D3DTSS_COLOROP, &oldAfter[0]);
                    m_dev->GetTextureStageState(extra + 1, D3DTSS_ALPHAOP, &oldAfter[1]);
                    m_dev->SetTextureStageState(extra + 1, D3DTSS_COLOROP, D3DTOP_DISABLE);
                    m_dev->SetTextureStageState(extra + 1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
                }
                m_dev->SetTexture(extra, nullptr);
                m_dev->SetTextureStageState(extra, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
                m_dev->SetTextureStageState(extra, D3DTSS_COLORARG1, D3DTA_CURRENT | D3DTA_ALPHAREPLICATE);
                m_dev->SetTextureStageState(extra, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
                m_dev->SetTextureStageState(extra, D3DTSS_ALPHAARG1, D3DTA_CURRENT);
                m_dev->SetTextureStageState(extra, D3DTSS_RESULTARG, D3DTA_CURRENT);
                m_dev->SetRenderState(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED);
            }
        }
        D3DMATRIX oldView, oldProj, view, proj;
        m_dev->GetTransform(D3DTS_VIEW, &oldView);
        m_dev->GetTransform(D3DTS_PROJECTION, &oldProj);
        memset(&view, 0, sizeof(view));
        view._11 = view._22 = view._33 = view._44 = 1;
        for (int i = 0; i < 4; ++i)
            for (int j = 0; j < 4; ++j)
                proj.m[i][j] = m_lightVP[j * 4 + i];
        m_dev->SetTransform(D3DTS_VIEW, &view);
        m_dev->SetTransform(D3DTS_PROJECTION, &proj);
        redraw();
        m_dev->SetTransform(D3DTS_VIEW, &oldView);
        m_dev->SetTransform(D3DTS_PROJECTION, &oldProj);
        m_dev->SetClipPlane(0, oldPlane);  // CLIPPLANEENABLE comes back with the other caster states
        if (building && extra < m_maxStages)
        {
            for (int k = 0; k < 6; ++k)
                m_dev->SetTextureStageState(extra, extraStates[k], oldExtra[k]);
            m_dev->SetTexture(extra, oldExtraTex);
            if (oldExtraTex)
                oldExtraTex->Release();
            if (extra + 1 < 8)
            {
                m_dev->SetTextureStageState(extra + 1, D3DTSS_COLOROP, oldAfter[0]);
                m_dev->SetTextureStageState(extra + 1, D3DTSS_ALPHAOP, oldAfter[1]);
            }
        }
    }

    for (size_t k = 0; k < sizeof(kCasterStates) / sizeof(kCasterStates[0]); ++k)
        m_dev->SetRenderState(kCasterStates[k], oldStates[k]);
    saved.Restore(m_dev);
    ++m_frameCasters;
    return true;
}

bool Shadows::EndFrame()
{
    // No new shadows this frame (shadows off, or nothing on the ground: a full-screen menu or screen): the last ones
    // are out of date, so the next frame draws none rather than those, fixed where they were.
    m_havePrev = false;
    if (!enabled || !m_frameSetup || !EnsureShaders())
        return false;
    if (!m_blurState)
    {
        ULONG before = DeviceRefs(m_dev);
        if (FAILED(m_dev->CreateStateBlock(D3DSBT_ALL, &m_blurState)))
            return false;
        m_internalRefs += DeviceRefs(m_dev) - before;
    }
    Resolve();  // the multisampled coverage into m_cast, which the blur reads
    SavedTarget saved;
    saved.Save(m_dev);
    m_blurState->Capture();
    m_dev->SetRenderTarget(0, m_litSurf);
    m_dev->SetDepthStencilSurface(nullptr);
    if (SUCCEEDED(m_dev->BeginScene()))
    {
        const float size = static_cast<float>(g_config.shadowSize);
        m_dev->SetVertexShader(nullptr);
        m_dev->SetPixelShader(m_blurPs);
        m_dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
        m_dev->SetRenderState(D3DRS_ZENABLE, FALSE);
        m_dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
        m_dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        m_dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
        m_dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
        m_dev->SetRenderState(D3DRS_CLIPPLANEENABLE, 0);
        m_dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
        m_dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
        m_dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        m_dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
        m_dev->SetTexture(0, m_cast);
        m_dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        m_dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        m_dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
        m_dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
        m_dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
        m_dev->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
        m_dev->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
        m_dev->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
        // taps at +-Softness texels; fade to no shadow over the outer 3% (the area covers the view, so rarely seen)
        const float texel[4] = {g_config.shadowSoftness / size, g_config.shadowSoftness / size, 0.03f,
                                g_config.shadowDarkness * darknessScale};
        const float building[4] = {g_config.buildingDarkness * darknessScale, 0, 0, 0};
        m_dev->SetPixelShaderConstantF(1, building, 1);
        m_dev->SetPixelShaderConstantF(0, texel, 1);
        struct V
        {
            float x, y, z, rhw, u, v;
        } q[4] = {{-0.5f, -0.5f, 0, 1, 0, 0},
                  {size - 0.5f, -0.5f, 0, 1, 1, 0},
                  {-0.5f, size - 0.5f, 0, 1, 0, 1},
                  {size - 0.5f, size - 0.5f, 0, 1, 1, 1}};
        m_dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(V));
        m_dev->EndScene();
        memcpy(m_prevShadowTex, m_curShadowTex, sizeof(m_prevShadowTex));
        m_havePrev = true;
    }
    m_blurState->Apply();
    saved.Restore(m_dev);
    return m_havePrev;
}

bool Shadows::SaveBmps(const std::wstring& dir)
{
    Resolve();  // this frame's coverage (EndFrame comes after)
    return m_castSurf && m_litSurf && SaveSurfaceBmp(m_dev, m_castSurf, dir + L"\\shadow_coverage.bmp") &&
           SaveSurfaceBmp(m_dev, m_litSurf, dir + L"\\shadow_blurred.bmp");
}

void Shadows::DrawOverlay()
{
    if (!overlay || !m_cast || !m_lit)
        return;
    // left: this frame's coverage; right: the blurred shadow texture the next frame's terrain uses
    const OverlayItem items[2] = {{m_cast, true}, {m_lit, true}};
    ::DrawOverlay(m_dev, m_overlayState, m_internalRefs, items, 2, 1);
}
