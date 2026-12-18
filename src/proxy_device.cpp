#include "proxy_device.h"
#include "camera.h"
#include "hotkey_filter.h"
#include "matrix.h"
#include "proxy_d3d9.h"
#include "overlay.h"

#include <cmath>
#include <cstdio>

void LogPresentParameters(const char* what, const D3DPRESENT_PARAMETERS* pp);

namespace
{
// [lighting] TerrainShading's values, as the log names them.
const char* TerrainShadingName(int mode)
{
    return mode == 3 ? "fine (normals at the vertices' spacing, each a plane fitted through the terraces)"
         : mode == 2 ? "mesh (the normals turned to each triangle's own slope at edges)"
                     : mode == 1 ? "normals (slopes shaded from the normals and the sun, the lightmap left out)"
                                 : "baked (BtS's lightmap, turned with the sun by the normals)";
}

const char* PrimName(D3DPRIMITIVETYPE t)
{
    switch (t)
    {
    case D3DPT_POINTLIST: return "points";
    case D3DPT_LINELIST: return "lines";
    case D3DPT_LINESTRIP: return "linestrip";
    case D3DPT_TRIANGLELIST: return "tris";
    case D3DPT_TRIANGLESTRIP: return "tristrip";
    case D3DPT_TRIANGLEFAN: return "trifan";
    default: return "?";
    }
}

// Length in bytes of a D3D9 shader token stream, up to and including the end token. Instruction tokens are
// walked one dword at a time (operand tokens always have bit 31 set, so they can't look like the end token);
// comment blocks, which can hold anything, are skipped by their length.
size_t ShaderSize(const DWORD* function)
{
    for (size_t i = 1; i < (1u << 18);)
    {
        DWORD token = function[i];
        if (token == 0x0000FFFF)
            return (i + 1) * sizeof(DWORD);
        if ((token & 0xFFFF) == 0xFFFE)
            i += 1 + ((token >> 16) & 0x7FFF);
        else
            ++i;
    }
    return 0;
}

std::string ShaderVersion(DWORD token)
{
    char buf[16];
    snprintf(buf, sizeof(buf), "%s_%u_%u", (token >> 16) == 0xFFFE ? "vs" : (token >> 16) == 0xFFFF ? "ps" : "??",
             (token >> 8) & 0xFF, token & 0xFF);
    return buf;
}

std::string Rect(const RECT* r)
{
    if (!r)
        return "null";
    char buf[64];
    snprintf(buf, sizeof(buf), "[%ld,%ld,%ld,%ld]", r->left, r->top, r->right, r->bottom);
    return buf;
}
}

ProxyDevice::ProxyDevice(IDirect3DDevice9* real, ProxyD3D9* parent)
    : Device9Forward(real), m_parent(parent), m_trace(m_registry), m_refl(real), m_water(real), m_shadows(real), m_light(real), m_waves(real), m_borders(real), m_haze(real), m_areaBorders(real), m_terrain(real), m_detail(real), m_perf(real)
{
    m_effects = EffectsAllowed();
    m_refl.enabled = m_effects && g_config.reflectionEnabled;
    m_refl.overlay = m_effects && g_config.overlayEnabled;
    m_water.enabled = m_effects && g_config.waterEnabled;
    m_borders.enabled = m_effects && g_config.terrainVertsPerPlot > 17;  // the terrain finer than the borders' grid
    m_haze.enabled = m_effects && !g_config.modelsUnderBorders.empty();
    if (m_haze.enabled)
        m_haze.models.Load(g_config.modelsUnderBorders, "[textures] ModelsUnderBorders");
    m_areaBorders.enabled = m_effects && !g_config.areaBorderTextures.empty();
    if (m_areaBorders.enabled)
        m_areaBorders.textures.Load(g_config.areaBorderTextures, "[textures] AreaBorderTextures");
    m_shadows.enabled = m_effects && g_config.shadowsEnabled;
    m_shadows.overlay = m_effects && g_config.shadowOverlay;
    m_light.enabled = m_effects && g_config.lightingEnabled;
    if (m_effects)
        LoadBakedTerrainLight();  // the terrain's re-light needs it, also once the lighting is switched on in game
    if (m_light.enabled)
    {
        const float* s = g_config.lightSun[kLightUnit];
        const float* a = g_config.lightAmbient[kLightUnit];
        Log::Write("lighting on from start (unit sun %.0f,%.0f,%.0f, ambient %.0f,%.0f,%.0f)", s[0] * 255, s[1] * 255,
                   s[2] * 255, a[0] * 255, a[1] * 255, a[2] * 255);
    }
    NewLightFrame();  // the first frame too
    if (m_shadows.enabled)
        Log::Write("sun shadows on from start (size %u, max radius %g)", g_config.shadowSize, g_config.shadowMaxRadius);
    m_refl.needed = m_water.enabled || m_refl.overlay;
    // [terrain tiles] PlotStamps<n>HideModels: the models the plot stamps stand in for (any game: the stamps are made
    // by the terrain hooks, not the effects).
    const std::wstring hidden = PlotStampsHiddenModels();
    m_hideModels = !hidden.empty();
    if (m_hideModels)
        m_hiddenModels.Load(hidden, "[terrain tiles] PlotStamps<n>HideModels");
    m_terrainDebug = g_config.terrainDebug;
    if (m_terrainDebug)
        Log::Write("terrain debug %d from start ([debug] TerrainDebug)", m_terrainDebug);
    if (!m_effects)
        Log::Write("effects off in this game (game id %s not in Games=%ls); passing everything through",
                   Log::GameId().c_str(), g_config.games.c_str());
    if (m_water.enabled)
        Log::Write("Reflective, dynamic water on from start");
    if (m_refl.enabled)
        Log::Write("reflection on from start (size %u, water height %g)", g_config.reflectionSize, g_config.waterHeight);
    D3DCAPS9 caps = {};
    if (SUCCEEDED(real->GetDeviceCaps(&caps)) && caps.MaxVertexShaderConst > 0)
        m_vsRegisters = caps.MaxVertexShaderConst < 256 ? caps.MaxVertexShaderConst : 256;
    Log::Write("device wrapped: VS %u.%u (%u float constants), PS %u.%u, max RTs %u, max texture %ux%u",
               (caps.VertexShaderVersion >> 8) & 0xFF, caps.VertexShaderVersion & 0xFF, caps.MaxVertexShaderConst,
               (caps.PixelShaderVersion >> 8) & 0xFF, caps.PixelShaderVersion & 0xFF, caps.NumSimultaneousRTs,
               caps.MaxTextureWidth, caps.MaxTextureHeight);
    if (caps.TextureFilterCaps & 0x00000400L)  // D3DPTFILTERCAPS_MINFANISOTROPY
        m_anisoMax = (std::min)(static_cast<DWORD>(g_config.anisotropy), (std::max)(caps.MaxAnisotropy, 1ul));
    m_aniso = m_effects && m_anisoMax > 1;
    if (m_effects)
        Log::Write("anisotropic filtering: %s (Anisotropy=%u, the card's most %u)",
                   m_aniso ? ("x" + std::to_string(m_anisoMax)).c_str() : "off", g_config.anisotropy, caps.MaxAnisotropy);
    if (g_config.dumpShaders)
        EnsureDir(Log::GameDir() + L"\\shaders");
    m_ghost = m_effects && g_config.ghostEnabled;
    if (m_ghost)
        Log::Write("ghost on from start (offset %g,%g,%g)", g_config.ghostOffset[0], g_config.ghostOffset[1],
                   g_config.ghostOffset[2]);
    m_terrainShading = g_config.terrainShading;
    if (m_effects && m_terrainShading)
        Log::Write("terrain shading: %s from start", TerrainShadingName(m_terrainShading));
    std::string modifiers = std::string(g_config.keyCtrl ? "ctrl+" : "") + (g_config.keyShift ? "shift+" : "") +
                            (g_config.keyAlt ? "alt+" : "");
    Log::Write("hotkeys (%skey): water %s, water normal map %s, shadows %s, lighting %s, light cycle %s, filtering %s, "
               "detail normals %s, reflection %s, reflection overlay %s, shadow overlay %s, ghost %s, trace %s, "
               "terrain shading %s",
               modifiers.c_str(),
               KeyName(g_config.waterKey).c_str(), KeyName(g_config.waterNormalKey).c_str(),
               KeyName(g_config.shadowsKey).c_str(),
               KeyName(g_config.lightingKey).c_str(), KeyName(g_config.lightCycleKey).c_str(),
               KeyName(g_config.anisotropyKey).c_str(), KeyName(g_config.detailNormalsKey).c_str(),
               KeyName(g_config.reflectionKey).c_str(),
               KeyName(g_config.overlayKey).c_str(), KeyName(g_config.shadowOverlayKey).c_str(),
               KeyName(g_config.ghostKey).c_str(), g_config.tracesEnabled ? KeyName(g_config.traceKey).c_str() : "off",
               KeyName(g_config.terrainShadingKey).c_str());
    // The keys the polling in Present acts on, kept from the game so that they don't set off its own commands too.
    std::vector<UINT> keys = {g_config.terrainDebugKey};
    if (g_config.tracesEnabled)
        keys.push_back(g_config.traceKey);
    if (m_effects)
        keys.insert(keys.end(), {g_config.waterKey, g_config.waterNormalKey, g_config.shadowsKey, g_config.lightingKey,
                                 g_config.lightCycleKey, g_config.anisotropyKey, g_config.detailNormalsKey,
                                 g_config.reflectionKey, g_config.overlayKey, g_config.shadowOverlayKey,
                                 g_config.ghostKey, g_config.compareKey, g_config.terrainShadingKey});
    D3DDEVICE_CREATION_PARAMETERS created = {};
    real->GetCreationParameters(&created);
    HotkeyFilter::Start(created.hFocusWindow, keys);
    m_requestFile = Log::GameDir() + L"\\trace.request";
    DeleteFileW(m_requestFile.c_str());  // a stale request from an earlier session shouldn't fire at startup
}

HRESULT ProxyDevice::QueryInterface(REFIID riid, void** ppvObj)
{
    if (!ppvObj)
        return E_POINTER;
    if (riid == IID_IUnknown || riid == IID_IDirect3DDevice9)
    {
        AddRef();
        *ppvObj = this;
        return S_OK;
    }
    HRESULT hr = m_real->QueryInterface(riid, ppvObj);
    Log::Write("IDirect3DDevice9::QueryInterface %s -> 0x%08x (passed through unwrapped)", Guid(riid).c_str(), static_cast<unsigned>(hr));
    return hr;
}

ULONG ProxyDevice::Release()
{
    ULONG refs = m_real->Release();
    const ULONG shotRefs = (m_compareShots[0] != nullptr) + (m_compareShots[1] != nullptr);  // a capture in progress
    bool timed = false;  // the frames since the log's last timing line, logged
    if (refs != 0 && refs == m_refl.InternalRefs() + m_water.InternalRefs() + m_shadows.InternalRefs() + m_deferRefs +
                                 m_light.InternalRefs() + m_waves.InternalRefs() + m_borders.InternalRefs() + m_terrain.InternalRefs() +
                                 m_detail.InternalRefs() + m_perf.InternalRefs() + m_haze.InternalRefs() + shotRefs)
    {
        // Only our own objects still hold the device: the game has let go, so release them, which destroys the
        // device, and the wrapper with it.
        m_perf.EndFrame();
        m_perf.Flush();
        Log::Write("%s", m_perf.Summary().c_str());
        timed = true;
        DropDeferred();  // first: it reads the device's reference count, so the device must still be alive
        m_haze.ReleaseAll();  // reads it too
        m_refl.ReleaseResources();
        m_water.ReleaseAll();
        m_shadows.ReleaseAll();
        m_light.ReleaseAll();  // last: these don't read the device's reference count
        m_waves.ReleaseAll();
        m_borders.ReleaseAll();
        m_terrain.ReleaseAll();
        m_detail.ReleaseAll();
        m_perf.ReleaseAll();
        for (IDirect3DSurface9*& shot : m_compareShots)
            if (shot)
                shot->Release(), shot = nullptr;
        refs = 0;
    }
    if (refs == 0)
    {
        if (!timed)
            Log::Write("%s", m_perf.Summary().c_str());
        Log::Write("device released after %u frames", m_frame);
        HotkeyFilter::Stop();
        delete this;
    }
    return refs;
}

HRESULT ProxyDevice::GetDirect3D(IDirect3D9** ppD3D9)
{
    if (!ppD3D9)
        return D3DERR_INVALIDCALL;
    m_parent->AddRef();
    *ppD3D9 = m_parent;
    return D3D_OK;
}

HRESULT ProxyDevice::Reset(D3DPRESENT_PARAMETERS* pPresentationParameters)
{
    LogPresentParameters("Reset", pPresentationParameters);
    m_water.ReleaseDefault();
    m_shadows.ReleaseDefault();
    m_terrain.ReleaseDefault();
    m_haze.ReleaseDefault();
    m_perf.EndFrame();
    m_perf.Flush();
    m_perf.ReleaseAll();  // queries: made again after the Reset
    DropDeferred();  // state blocks must go before Reset
    m_refl.ReleaseResources();  // D3DPOOL_DEFAULT objects and state blocks must be gone before Reset; made again on use
    HRESULT hr = m_real->Reset(pPresentationParameters);
    Log::Write("Reset -> 0x%08x", static_cast<unsigned>(hr));
    return hr;
}

HRESULT ProxyDevice::Present(CONST RECT* pSourceRect, CONST RECT* pDestRect, HWND hDestWindowOverride,
                             CONST RGNDATA* pDirtyRegion)
{
    GU_FIRST_CALL("IDirect3DDevice9::Present");
    const double presentStart = Perf::Now();
    if (m_trace.Active() && m_refl.SaveBmp(m_trace.Dir() + L"\\reflection.bmp"))
        m_trace.Event("{\"ev\":\"reflection_saved\",\"file\":\"reflection.bmp\"}");
    if (m_trace.Active() && m_water.SaveRefractionBmp(m_trace.Dir() + L"\\refraction.bmp"))
        m_trace.Event("{\"ev\":\"refraction_saved\",\"file\":\"refraction.bmp\"}");
    if (m_trace.Active() && m_shadows.SaveBmps(m_trace.Dir()))
        m_trace.Event("{\"ev\":\"shadows_saved\"}");
    // A trace's first frame as it was drawn (before the debug overlays), to tie what's on the screen to its draws.
    if (m_trace.Active() && m_frameSavedFor != m_trace.Dir())
    {
        m_frameSavedFor = m_trace.Dir();
        IDirect3DSurface9* shot = CopyBackBuffer(m_real);
        if (shot && SavePng(shot, m_trace.Dir() + L"\\frame.png"))
            m_trace.Event("{\"ev\":\"frame_saved\",\"file\":\"frame.png\",\"terrain_debug\":" +
                          std::to_string(m_terrainDebug) + "}");
        if (shot)
            shot->Release();
    }
    m_haze.EndFrame();
    if (m_compareStep)
    {
        m_compareShots[m_compareStep - 1] = CopyBackBuffer(m_real);
        Log::Write("screenshot: frame %u copied (%s)", m_frame, m_compareStep == 1 ? "on" : "off");
    }
    m_perf.Begin(Perf::kShadowBlur);
    if (!m_shadows.EndFrame())
        m_perf.Cancel(Perf::kShadowBlur);
    else
        m_perf.End(Perf::kShadowBlur);
    m_refl.DrawOverlay();
    m_shadows.DrawOverlay();
    m_perf.EndFrame();
    const double gamePresentStart = Perf::Now();
    HRESULT hr = m_real->Present(pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion);
    const double gamePresentEnd = Perf::Now();
    m_perf.StartFrame();
    ++m_frame;
    if (m_frame % 1000 == 0)
        Log::Write("frame %u: %u draws, %u primitives, %u render-target switches, %u ghost redraws, %u reflection "
                   "redraws, %u reflective, dynamic water draws, %u shadow casters, %u shadowed ground draws, %u blob "
                   "shadows skipped, %u painted shadows skipped, %u selection decals moved above the water, %u sea "
                   "resource draws kept for the next frame's reflection and refraction",
                   m_frame, m_frameDraws, m_framePrims, m_frameRtSwitches, m_frameGhosts, m_refl.FrameRedraws(),
                   m_frameWaterDraws, m_shadows.FrameCasters(), m_shadows.FrameReceivers(), m_frameBlobsSkipped,
                   m_framePaintedSkipped, m_frameDeferred, m_frameSeaModels);
    if (m_frame % 1000 == 0)
    {
        Log::Write("%s", m_perf.Summary().c_str());
        const std::string sets = TileSetsSummary();
        if (!sets.empty())
            Log::Write("%s", sets.c_str());
        const std::string land = LandBlendsSummary();
        if (!land.empty())
            Log::Write("%s", land.c_str());
    }
    m_waterLastFrame = m_frameWaterDraws > 0;
    m_frameDraws = m_frameRtSwitches = m_framePrims = m_frameGhosts = m_frameWaterDraws = m_frameBlobsSkipped = m_framePaintedSkipped = m_frameDeferred = 0;
    m_frameSeaModels = 0;
    // This frame's sea resources wait for the next frame's water; last frame's, if this frame drew no water, go.
    ReleaseSeaDraws(m_seaReplay);
    m_seaReplay.swap(m_seaHeld);
    TrimStateBlocks(false);
    bool* effects[5] = {&m_refl.enabled, &m_water.enabled, &m_shadows.enabled, &m_light.enabled, &m_aniso};
    if (m_compareStep == 1)
    {
        for (int i = 0; i < 5; ++i)
            m_compareSaved[i] = *effects[i], *effects[i] = false;
        m_compareStep = 2;
    }
    else if (m_compareStep == 2)
    {
        for (int i = 0; i < 5; ++i)
            *effects[i] = m_compareSaved[i];
        m_compareStep = 0;
        for (int i = 0; i < 2; ++i)
        {
            const std::wstring path = m_comparePath + (i == 0 ? L"_on.png" : L"_off.png");
            Log::Write("screenshot %ls: %s", path.c_str(), SavePng(m_compareShots[i], path) ? "saved" : "failed");
            if (m_compareShots[i])
                m_compareShots[i]->Release();
            m_compareShots[i] = nullptr;
        }
    }
    m_refl.NewFrame();
    m_water.NewFrame();
    m_shadows.NewFrame();
    Camera::NewFrame();
    NewLightFrame();
    if (m_shadows.enabled && g_config.hillShadows)
    {
        m_perf.Begin(Perf::kHillMask);
        if (m_terrain.UpdateHills(m_light.SunDirection(), g_config.shadowDarkness * m_light.ShadowScale(),
                                  m_shadows.viewGround))
            m_perf.End(Perf::kHillMask), m_perf.CountHillBuild(m_terrain.HillWhy());
        else
            m_perf.Cancel(Perf::kHillMask);
    }
    {
        double read = 0, upload = 0, bytes = 0;
        m_terrain.TakeStats(read, upload, bytes);
        m_perf.AddTerrain(read, upload, bytes);
    }

    m_trace.FrameDone();

    // Hotkeys: exactly the modifiers plus a key, edge-triggered, only while the game's window is in front. A key of 0
    // is disabled. Alt is the left Alt only: AltGr (right Alt, which Windows reports as Ctrl+Alt) types characters on
    // many keyboards. Effect toggles only where effects are allowed; traces only when [debug] Traces=1.
    auto down = [](int vk) { return vk != 0 && (GetAsyncKeyState(vk) & 0x8000) != 0; };
    DWORD foregroundPid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &foregroundPid);
    const bool inFront = foregroundPid == GetCurrentProcessId();
    const bool ctrl = down(VK_CONTROL), shift = down(VK_SHIFT), alt = down(VK_LMENU) && !down(VK_RMENU);
    auto combo = [&](UINT key, bool& wasDown) {
        bool isDown = inFront && down(static_cast<int>(key)) && ctrl == g_config.keyCtrl &&
                      shift == g_config.keyShift && alt == g_config.keyAlt;
        bool pressed = isDown && !wasDown;
        wasDown = isDown;
        return pressed;
    };
    bool pressed = g_config.tracesEnabled && combo(g_config.traceKey, m_keyWasDown);
    if (pressed)
        Log::Write("trace key pressed at frame %u", m_frame);
    if (!m_effects)
    {
        // effects not allowed in this game: no toggles (traces above still work for debugging)
    }
    else if (combo(g_config.ghostKey, m_ghostKeyWasDown))
    {
        m_ghost = !m_ghost;
        Log::Write("ghost %s at frame %u (offset %g,%g,%g)", m_ghost ? "on" : "off", m_frame, g_config.ghostOffset[0],
                   g_config.ghostOffset[1], g_config.ghostOffset[2]);
    }
    if (m_effects && combo(g_config.reflectionKey, m_reflKeyWasDown))
    {
        m_refl.enabled = !m_refl.enabled;
        Log::Write("reflection %s at frame %u", m_refl.enabled ? "on" : "off", m_frame);
    }
    if (m_effects && combo(g_config.waterKey, m_waterKeyWasDown))
    {
        m_water.enabled = !m_water.enabled;
        Log::Write("Reflective, dynamic water %s at frame %u", m_water.enabled ? "on" : "off", m_frame);
    }
    if (m_effects && combo(g_config.waterNormalKey, m_waterNormalKeyWasDown))
        m_water.NextNormalMap();
    if (m_effects && combo(g_config.overlayKey, m_overlayKeyWasDown))
    {
        m_refl.overlay = !m_refl.overlay;
        Log::Write("reflection overlay %s at frame %u", m_refl.overlay ? "on" : "off", m_frame);
    }
    if (m_effects && combo(g_config.shadowsKey, m_shadowsKeyWasDown))
    {
        m_shadows.enabled = !m_shadows.enabled;
        Log::Write("sun shadows %s at frame %u", m_shadows.enabled ? "on" : "off", m_frame);
    }
    if (m_effects && combo(g_config.lightingKey, m_lightKeyWasDown))
    {
        m_light.enabled = !m_light.enabled;
        Log::Write("lighting %s at frame %u", m_light.enabled ? "on" : "off", m_frame);
    }
    if (m_effects && m_anisoMax > 1 && combo(g_config.anisotropyKey, m_anisoKeyWasDown))
    {
        m_aniso = !m_aniso;
        Log::Write("anisotropic filtering %s at frame %u", m_aniso ? "on" : "off", m_frame);
    }
    if (m_effects && combo(g_config.detailNormalsKey, m_detailKeyWasDown))
    {
        m_detail.enabled = !m_detail.enabled;
        Log::Write("detail normals %s at frame %u", m_detail.enabled ? "on" : "off", m_frame);
    }
    if (m_effects && combo(g_config.terrainShadingKey, m_shadingKeyWasDown))
    {
        m_terrainShading = (m_terrainShading + 1) % 4;
        Log::Write("terrain shading: %s at frame %u", TerrainShadingName(m_terrainShading), m_frame);
    }
    if (m_effects && combo(g_config.lightCycleKey, m_lightCycleKeyWasDown))
    {
        m_light.cyclePaused = !m_light.cyclePaused;
        Log::Write("light cycle %s at frame %u (step %.2f)", m_light.cyclePaused ? "paused" : "playing", m_frame,
                   m_light.CyclePos());
    }
    if (combo(g_config.compareKey, m_compareKeyWasDown) && m_effects && m_compareStep == 0)
    {
        SYSTEMTIME t;
        GetLocalTime(&t);
        wchar_t name[64];
        swprintf(name, 64, L"%04u-%02u-%02u_%02u%02u%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
        EnsureDir(Log::GameDir() + L"\\screenshots");
        m_comparePath = Log::GameDir() + L"\\screenshots\\GraphicsUpgrade_" + name;
        m_compareStep = 1;
    }
    if (combo(g_config.terrainDebugKey, m_terrainDebugKeyWasDown))
    {
        static const char* const kModes[5] = {"off", "1 (layers opaque)", "2 (a flat colour a layer, on magenta)",
                                              "3 (a flat colour a layer with its alpha as BtS reads it, on magenta)",
                                              "4 (a flat colour a layer with its alpha as our shader reads it, on magenta)"};
        m_terrainDebug = (m_terrainDebug + 1) % 5;
        m_shadows.debugFlat[3] = 0;
        Log::Write("terrain debug %s at frame %u", kModes[m_terrainDebug], m_frame);
    }
    if (m_effects && combo(g_config.shadowOverlayKey, m_shadowOverlayKeyWasDown))
    {
        m_shadows.overlay = !m_shadows.overlay;
        Log::Write("shadow overlay %s at frame %u", m_shadows.overlay ? "on" : "off", m_frame);
    }
    // The reflection pass only runs when something uses it: the water, or the debug overlay.
    m_refl.needed = m_water.enabled || m_refl.overlay;
    bool automatic = g_config.tracesEnabled && g_config.autoTraceFrame > 0 &&
                     m_frame == static_cast<uint32_t>(g_config.autoTraceFrame);
    // Trigger file: <output>/<game>/trace.request (checked every 10 frames), for keyboards that swallow the hotkey
    // and for starting traces from outside the game.
    bool requested = false;
    if (g_config.tracesEnabled && m_frame % 10 == 0 &&
        GetFileAttributesW(m_requestFile.c_str()) != INVALID_FILE_ATTRIBUTES)
    {
        DeleteFileW(m_requestFile.c_str());
        requested = true;
        Log::Write("trace requested by %ls at frame %u", m_requestFile.c_str(), m_frame);
    }
    if ((pressed || automatic || requested) && !m_trace.Active())
    {
        m_trace.Begin(m_frame, g_config.traceFrames, m_vsRegisters);  // everything after this Present
        if (m_light.CycleActive())
            Log::Write("trace: lighting on, light colour cycle at step %.2f, %s", m_light.CyclePos(),
                       m_light.Describe().c_str());
        else
            Log::Write("trace: lighting %s%s", m_light.enabled ? "on" : "off",
                       g_config.lightCycleOn ? " (the light colour cycle isn't applied)" : "");
    }
    m_perf.AddPresent((gamePresentStart - presentStart) + (Perf::Now() - gamePresentEnd));
    return hr;
}

// The light cycle moves on, and what it drives follows: the shadows' sun and darkness, and the water's sun.
void ProxyDevice::NewLightFrame()
{
    m_light.NewFrame();
    m_light.hidePaintedTreeShadows = m_shadows.enabled;
    m_shadows.sunDirection = m_light.SunDirection();
    m_shadows.darknessScale = m_light.ShadowScale();
    m_water.sunColour = m_light.WaterSun();  // the lighting's (the moon's glint at night), or Colonization's
    // The sun the glint follows, on the sea and the rivers.
    m_water.sunDirection = m_light.SunDirection();
    m_water.dayFraction = m_light.CycleActive() && g_config.lightCycleStepCount > 0
                              ? static_cast<float>(m_light.CyclePos() / g_config.lightCycleStepCount)
                              : -1.0f;
    // Rivers: their ripples lit from the lighting's sun, as the terrain (LightDirection, else the shadows' sun with
    // MatchShadowDirection=1), and the glint off them (with the water on).
    m_shadows.riverSun = !m_light.enabled              ? nullptr
                         : g_config.haveLightDirection   ? g_config.lightDirection
                         : g_config.matchShadowDirection ? m_light.SunDirection()
                                                         : nullptr;
    m_shadows.riverGlint = m_water.enabled ? g_config.riverGlint : 0;
    m_shadows.riverShimmer = m_water.enabled ? g_config.riverShimmer : 0.0f;
    if (!m_shadows.glintSky)
        m_shadows.glintSky = [this](const float* vp, float* rot, float& fade) { return m_water.GlintSky(vp, rot, fade); };
}

HRESULT ProxyDevice::BeginScene()
{
    GU_FIRST_CALL("IDirect3DDevice9::BeginScene");
    m_trace.Event("{\"ev\":\"begin_scene\"}");
    return m_real->BeginScene();
}

HRESULT ProxyDevice::EndScene()
{
    ReplayDeferred();  // normally already replayed after the water; never carried past the scene
    m_trace.Event("{\"ev\":\"end_scene\"}");
    return m_real->EndScene();
}

HRESULT ProxyDevice::CreateTexture(UINT Width, UINT Height, UINT Levels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool,
                                   IDirect3DTexture9** ppTexture, HANDLE* pSharedHandle)
{
    HRESULT hr = m_real->CreateTexture(Width, Height, Levels, Usage, Format, Pool, ppTexture, pSharedHandle);
    if (SUCCEEDED(hr) && ppTexture && *ppTexture)
    {
        m_shadows.ForgetTexture(*ppTexture);  // a new texture at a possibly reused address
        m_detail.ForgetTexture(*ppTexture);
        m_light.ForgetTexture(*ppTexture);
        m_hiddenModels.Forget(*ppTexture);
        m_haze.ForgetTexture(*ppTexture);
        m_areaBorders.ForgetTexture(*ppTexture);
    }
    if (Usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL))
        Log::Write("CreateTexture %ux%u levels %u usage 0x%x fmt %u pool %u -> 0x%08x tex %s", Width, Height, Levels,
                   Usage, Format, Pool, static_cast<unsigned>(hr),
                   SUCCEEDED(hr) && ppTexture ? Ptr(*ppTexture).c_str() : "-");
    return hr;
}

HRESULT ProxyDevice::CreateVertexBuffer(UINT Length, DWORD Usage, DWORD FVF, D3DPOOL Pool,
                                        IDirect3DVertexBuffer9** ppVertexBuffer, HANDLE* pSharedHandle)
{
    HRESULT hr = m_real->CreateVertexBuffer(Length, Usage, FVF, Pool, ppVertexBuffer, pSharedHandle);
    if (SUCCEEDED(hr) && ppVertexBuffer && *ppVertexBuffer)
        m_terrain.ForgetBuffer(*ppVertexBuffer);  // a new buffer at a possibly reused address
    return hr;
}

HRESULT ProxyDevice::CreateCubeTexture(UINT EdgeLength, UINT Levels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool,
                                       IDirect3DCubeTexture9** ppCubeTexture, HANDLE* pSharedHandle)
{
    HRESULT hr = m_real->CreateCubeTexture(EdgeLength, Levels, Usage, Format, Pool, ppCubeTexture, pSharedHandle);
    Log::Write("CreateCubeTexture %u levels %u usage 0x%x fmt %u pool %u -> 0x%08x tex %s", EdgeLength, Levels, Usage,
               Format, Pool, static_cast<unsigned>(hr),
               SUCCEEDED(hr) && ppCubeTexture ? Ptr(*ppCubeTexture).c_str() : "-");
    return hr;
}

HRESULT ProxyDevice::CreateRenderTarget(UINT Width, UINT Height, D3DFORMAT Format, D3DMULTISAMPLE_TYPE MultiSample,
                                        DWORD MultisampleQuality, BOOL Lockable, IDirect3DSurface9** ppSurface,
                                        HANDLE* pSharedHandle)
{
    HRESULT hr = m_real->CreateRenderTarget(Width, Height, Format, MultiSample, MultisampleQuality, Lockable, ppSurface,
                                            pSharedHandle);
    Log::Write("CreateRenderTarget %ux%u fmt %u ms %u/%u lockable %d -> 0x%08x surf %s", Width, Height, Format,
               MultiSample, MultisampleQuality, Lockable, static_cast<unsigned>(hr),
               SUCCEEDED(hr) && ppSurface ? Ptr(*ppSurface).c_str() : "-");
    return hr;
}

HRESULT ProxyDevice::CreateDepthStencilSurface(UINT Width, UINT Height, D3DFORMAT Format,
                                               D3DMULTISAMPLE_TYPE MultiSample, DWORD MultisampleQuality,
                                               BOOL Discard, IDirect3DSurface9** ppSurface, HANDLE* pSharedHandle)
{
    HRESULT hr = m_real->CreateDepthStencilSurface(Width, Height, Format, MultiSample, MultisampleQuality, Discard,
                                                   ppSurface, pSharedHandle);
    Log::Write("CreateDepthStencilSurface %ux%u fmt %u ms %u/%u discard %d -> 0x%08x surf %s", Width, Height, Format,
               MultiSample, MultisampleQuality, Discard, static_cast<unsigned>(hr),
               SUCCEEDED(hr) && ppSurface ? Ptr(*ppSurface).c_str() : "-");
    return hr;
}

void ProxyDevice::RegisterShader(const char* kind, const void* shader, const DWORD* function)
{
    size_t size = function ? ShaderSize(function) : 0;
    ShaderInfo info;
    info.version = function ? ShaderVersion(function[0]) : kind;
    info.hash = size ? Fnv1a(function, size) : 0;
    if (size)
    {
        size_t i = 1;
        while (i * sizeof(DWORD) < size && (function[i] & 0xFFFF) == 0xFFFE)
            i += 1 + ((function[i] >> 16) & 0x7FFF);
        info.codeHash = Fnv1a(function + i, size - i * sizeof(DWORD), Fnv1a(function, sizeof(DWORD)));
        ParseConstantTable(function, size, info);
    }
    m_registry.shaders[shader] = info;
    if (size && g_config.dumpShaders && m_dumpedShaders.insert(info.hash).second)
    {
        std::wstring path = Log::GameDir() + L"\\shaders\\" + Widen(info.version + "_" + Hex64(info.hash)) + L".bin";
        bool exists = GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
        if (!exists)
            WriteBytes(path, function, size);
        Log::Write("new %s %s %s, %zu bytes%s; constants: %s", kind, info.version.c_str(), Hex64(info.hash).c_str(),
                   size, exists ? " (already dumped)" : "", info.constants.empty() ? "-" : info.constants.c_str());
    }
}

HRESULT ProxyDevice::CreateVertexShader(CONST DWORD* pFunction, IDirect3DVertexShader9** ppShader)
{
    HRESULT hr = m_real->CreateVertexShader(pFunction, ppShader);
    if (SUCCEEDED(hr) && ppShader && *ppShader)
        RegisterShader("vertex shader", *ppShader, pFunction);
    return hr;
}

HRESULT ProxyDevice::CreatePixelShader(CONST DWORD* pFunction, IDirect3DPixelShader9** ppShader)
{
    HRESULT hr = m_real->CreatePixelShader(pFunction, ppShader);
    if (SUCCEEDED(hr) && ppShader && *ppShader)
        RegisterShader("pixel shader", *ppShader, pFunction);
    return hr;
}

HRESULT ProxyDevice::CreateVertexDeclaration(CONST D3DVERTEXELEMENT9* pVertexElements,
                                             IDirect3DVertexDeclaration9** ppDecl)
{
    HRESULT hr = m_real->CreateVertexDeclaration(pVertexElements, ppDecl);
    if (SUCCEEDED(hr) && ppDecl && *ppDecl && pVertexElements)
    {
        size_t n = 0;
        while (pVertexElements[n].Stream != 0xFF && n < 64)
            ++n;
        uint64_t hash = Fnv1a(pVertexElements, n * sizeof(D3DVERTEXELEMENT9));
        m_registry.decls[*ppDecl] = hash;
        if (m_loggedDecls.insert(hash).second)
        {
            // stream.offset type usage index, e.g. "0.0 t2 u0 i0" = stream 0, offset 0, FLOAT3, POSITION0
            std::string elems;
            for (size_t i = 0; i < n; ++i)
            {
                const D3DVERTEXELEMENT9& e = pVertexElements[i];
                char buf[64];
                snprintf(buf, sizeof(buf), "%s%u.%u t%u u%u i%u", i ? ", " : "", e.Stream, e.Offset, e.Type, e.Usage,
                         e.UsageIndex);
                elems += buf;
            }
            Log::Write("new vertex declaration %s: %s", Hex64(hash).c_str(), elems.c_str());
        }
    }
    return hr;
}

HRESULT ProxyDevice::SetRenderTarget(DWORD RenderTargetIndex, IDirect3DSurface9* pRenderTarget)
{
    ++m_frameRtSwitches;
    if (m_trace.Active())
        m_trace.Event("{\"ev\":\"set_rt\",\"i\":" + std::to_string(RenderTargetIndex) +
                      ",\"surf\":" + m_trace.SurfaceRef(pRenderTarget) + "}");
    return m_real->SetRenderTarget(RenderTargetIndex, pRenderTarget);
}

HRESULT ProxyDevice::SetDepthStencilSurface(IDirect3DSurface9* pNewZStencil)
{
    if (m_trace.Active())
        m_trace.Event("{\"ev\":\"set_ds\",\"surf\":" + m_trace.SurfaceRef(pNewZStencil) + "}");
    return m_real->SetDepthStencilSurface(pNewZStencil);
}

HRESULT ProxyDevice::Clear(DWORD Count, CONST D3DRECT* pRects, DWORD Flags, D3DCOLOR Color, float Z, DWORD Stencil)
{
    if (m_trace.Active())
    {
        char buf[160];
        snprintf(buf, sizeof(buf), "{\"ev\":\"clear\",\"rects\":%u,\"flags\":%u,\"color\":\"%08x\",\"z\":%g,\"stencil\":%u}",
                 Count, Flags, Color, Z, Stencil);
        m_trace.Event(buf);
    }
    // [debug] TerrainDebug 2, 3: the frame cleared to magenta, so a gap in the terrain shows.
    if (m_terrainDebug >= 2 && (Flags & D3DCLEAR_TARGET) && DrawingToBackBuffer())
        Color = 0xFFFF00FF;
    return m_real->Clear(Count, pRects, Flags, Color, Z, Stencil);
}

bool ProxyDevice::DrawingToBackBuffer()
{
    IDirect3DSurface9 *rt = nullptr, *bb = nullptr;
    m_real->GetRenderTarget(0, &rt);
    m_real->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
    const bool same = rt && rt == bb;
    if (rt)
        rt->Release();
    if (bb)
        bb->Release();
    return same;
}

HRESULT ProxyDevice::StretchRect(IDirect3DSurface9* pSourceSurface, CONST RECT* pSourceRect,
                                 IDirect3DSurface9* pDestSurface, CONST RECT* pDestRect, D3DTEXTUREFILTERTYPE Filter)
{
    if (m_trace.Active())
        m_trace.Event("{\"ev\":\"stretch_rect\",\"src\":" + m_trace.SurfaceRef(pSourceSurface) +
                      ",\"srect\":" + Rect(pSourceRect) + ",\"dst\":" + m_trace.SurfaceRef(pDestSurface) +
                      ",\"drect\":" + Rect(pDestRect) + ",\"filter\":" + std::to_string(Filter) + "}");
    return m_real->StretchRect(pSourceSurface, pSourceRect, pDestSurface, pDestRect, Filter);
}

HRESULT ProxyDevice::UpdateSurface(IDirect3DSurface9* pSourceSurface, CONST RECT* pSourceRect,
                                   IDirect3DSurface9* pDestinationSurface, CONST POINT* pDestPoint)
{
    if (m_trace.Active())
        m_trace.Event("{\"ev\":\"update_surface\",\"src\":" + m_trace.SurfaceRef(pSourceSurface) +
                      ",\"dst\":" + m_trace.SurfaceRef(pDestinationSurface) + "}");
    return m_real->UpdateSurface(pSourceSurface, pSourceRect, pDestinationSurface, pDestPoint);
}

HRESULT ProxyDevice::GetRenderTargetData(IDirect3DSurface9* pRenderTarget, IDirect3DSurface9* pDestSurface)
{
    if (m_trace.Active())
        m_trace.Event("{\"ev\":\"get_rt_data\",\"src\":" + m_trace.SurfaceRef(pRenderTarget) +
                      ",\"dst\":" + m_trace.SurfaceRef(pDestSurface) + "}");
    return m_real->GetRenderTargetData(pRenderTarget, pDestSurface);
}

HRESULT ProxyDevice::ColorFill(IDirect3DSurface9* pSurface, CONST RECT* pRect, D3DCOLOR color)
{
    if (m_trace.Active())
    {
        char buf[32];
        snprintf(buf, sizeof(buf), "%08x", color);
        m_trace.Event("{\"ev\":\"color_fill\",\"surf\":" + m_trace.SurfaceRef(pSurface) + ",\"rect\":" + Rect(pRect) +
                      ",\"color\":\"" + buf + "\"}");
    }
    return m_real->ColorFill(pSurface, pRect, color);
}

HRESULT ProxyDevice::SetClipPlane(DWORD Index, CONST float* pPlane)
{
    if (m_trace.Active() && pPlane)
    {
        char buf[160];
        snprintf(buf, sizeof(buf), "{\"ev\":\"clip_plane\",\"i\":%u,\"plane\":[%g,%g,%g,%g]}", Index, pPlane[0],
                 pPlane[1], pPlane[2], pPlane[3]);
        m_trace.Event(buf);
    }
    return m_real->SetClipPlane(Index, pPlane);
}

HRESULT ProxyDevice::SetVertexShaderConstantI(UINT StartRegister, CONST int* pConstantData, UINT Vector4iCount)
{
    if (m_trace.Active())
        m_trace.Event("{\"ev\":\"vs_const_i\",\"start\":" + std::to_string(StartRegister) +
                      ",\"count\":" + std::to_string(Vector4iCount) + "}");
    return m_real->SetVertexShaderConstantI(StartRegister, pConstantData, Vector4iCount);
}

HRESULT ProxyDevice::SetLight(DWORD Index, CONST D3DLIGHT9* pLight)
{
    if (pLight && m_loggedLights.size() < 64 && m_loggedLights.insert(Fnv1a(pLight, sizeof(*pLight))).second)
    {
        const D3DLIGHT9& l = *pLight;
        Log::Write("fixed-function light %u: type %u diffuse %.3f,%.3f,%.3f ambient %.3f,%.3f,%.3f specular %.3f,%.3f,%.3f "
                   "direction %.3f,%.3f,%.3f",
                   Index, l.Type, l.Diffuse.r, l.Diffuse.g, l.Diffuse.b, l.Ambient.r, l.Ambient.g, l.Ambient.b,
                   l.Specular.r, l.Specular.g, l.Specular.b, l.Direction.x, l.Direction.y, l.Direction.z);
    }
    NoteLightSlot(Index);
    return m_real->SetLight(Index, pLight);
}

HRESULT ProxyDevice::LightEnable(DWORD Index, BOOL Enable)
{
    if (Enable)
        m_light.NoteLightSlot(Index);
    NoteLightSlot(Index);
    return m_real->LightEnable(Index, Enable);
}

void ProxyDevice::NoteLightSlot(DWORD index)
{
    if (index < m_lightSlotsSeen.size() && m_lightSlotsSeen[index])
        return;
    if (index >= 4096)  // not kept: each such call counts as new
    {
        ++m_lightGen;
        return;
    }
    if (index >= m_lightSlotsSeen.size())
        m_lightSlotsSeen.resize(index + 1, 0);
    m_lightSlotsSeen[index] = 1;
    ++m_lightGen;
}

HRESULT ProxyDevice::SetRenderState(D3DRENDERSTATETYPE State, DWORD Value)
{
    if (State == D3DRS_AMBIENT && m_loggedLights.size() < 64 && m_loggedLights.insert(0xA3B1E7ull << 32 | Value).second)
        Log::Write("fixed-function ambient %08x (%u,%u,%u)", Value, (Value >> 16) & 0xFF, (Value >> 8) & 0xFF,
                   Value & 0xFF);
    return m_real->SetRenderState(State, Value);
}

HRESULT ProxyDevice::SetVertexShaderConstantB(UINT StartRegister, CONST BOOL* pConstantData, UINT BoolCount)
{
    if (m_trace.Active())
        m_trace.Event("{\"ev\":\"vs_const_b\",\"start\":" + std::to_string(StartRegister) +
                      ",\"count\":" + std::to_string(BoolCount) + "}");
    return m_real->SetVertexShaderConstantB(StartRegister, pConstantData, BoolCount);
}

void ProxyDevice::CountDraw(UINT primitives)
{
    ++m_frameDraws;
    m_framePrims += primitives;
}

template <class Redraw>
void ProxyDevice::Ghost(Redraw redraw)
{
    if (!m_ghost)
        return;
    const float* off = g_config.ghostOffset;
    IDirect3DVertexShader9* vs = nullptr;
    m_real->GetVertexShader(&vs);
    if (vs)
    {
        // Shader path (TCiv4Skinning*, TCiv4Mech*): world-space bones, then mtxViewProj. Moving the object by `off` in
        // world space adds (row.xyz . off) to each register's w, since each output component is reg . (pos, 1).
        auto it = m_registry.shaders.find(vs);
        vs->Release();
        if (it == m_registry.shaders.end() || it->second.viewProj < 0 || it->second.worldBones < 0)
            return;
        UINT reg = static_cast<UINT>(it->second.viewProj);
        float vp[16], camera[16], shifted[16], regShifted[16];
        if (FAILED(m_real->GetVertexShaderConstantF(reg, vp, 4)) || !Camera::UnitWorldToClip(m_real, it->second, camera))
            return;
        memcpy(shifted, camera, sizeof(camera));
        for (int r = 0; r < 4; ++r)
            shifted[r * 4 + 3] += camera[r * 4 + 0] * off[0] + camera[r * 4 + 1] * off[1] + camera[r * 4 + 2] * off[2];
        if (!Camera::UnitViewProj(m_real, it->second, shifted, regShifted))
            return;
        m_real->SetVertexShaderConstantF(reg, regShifted, 4);
        redraw();
        m_real->SetVertexShaderConstantF(reg, vp, 4);
        if (m_trace.Active())
            m_trace.Event("{\"ev\":\"ghost\",\"path\":\"vs\",\"reg\":" + std::to_string(reg) + "}");
    }
    else
    {
        // Fixed-function path: only skinned draws (Gamebryo's fixed-function vertex blending: ship rigging, hulls).
        // Row vectors: (p + off) * View = p * View + off * View, so off * View adds to View's translation row.
        DWORD blend = D3DVBF_DISABLE;
        m_real->GetRenderState(D3DRS_VERTEXBLEND, &blend);
        if (blend == D3DVBF_DISABLE)
            return;
        DWORD fvf = 0;
        m_real->GetFVF(&fvf);
        if (!SkinnedLitFvf(fvf))
            return;
        D3DMATRIX view, shifted;
        if (FAILED(m_real->GetTransform(D3DTS_VIEW, &view)))
            return;
        shifted = view;
        for (int c = 0; c < 4; ++c)
            shifted.m[3][c] += off[0] * view.m[0][c] + off[1] * view.m[1][c] + off[2] * view.m[2][c];
        m_real->SetTransform(D3DTS_VIEW, &shifted);
        redraw();
        m_real->SetTransform(D3DTS_VIEW, &view);
        if (m_trace.Active())
            m_trace.Event("{\"ev\":\"ghost\",\"path\":\"ff\",\"vblend\":" + std::to_string(blend) + "}");
    }
    ++m_frameGhosts;
}

// [debug] TerrainDebug, for finding what draws a mark on the terrain: 1, BtS's terrain layers drawn as BtS draws them
// but opaque (no blending, no alpha test), so a lower layer can't show through; 2, each layer a flat colour of its own
// (by its blend sheet), opaque, through the fixed-function pipeline with the draw's own mtxWorldViewProj; 3, the same
// colours with each sheet's alpha, blended as BtS blends them. With 2 and 3 the rest of the 3D scene isn't drawn (the
// interface's pre-transformed draws are) and the frame is cleared to magenta (Clear), so a gap shows magenta. 4, the
// colours of 2 and 3 with each sheet's alpha as GraphicsUpgrade's own terrain shader reads it (inside the square's
// tile, BlendTileClamp; needs that shader: the lighting or the shadows on), on magenta as 2 and 3.
template <class Draw>
bool ProxyDevice::TerrainDebug(Draw& draw, HRESULT& hr)
{
    IDirect3DVertexShader9* shader = nullptr;
    m_real->GetVertexShader(&shader);
    const ShaderInfo* vs = nullptr;
    if (shader)
    {
        auto it = m_registry.shaders.find(shader);
        if (it != m_registry.shaders.end())
            vs = &it->second;
        shader->Release();
    }
    hr = D3D_OK;
    m_shadows.debugFlat[3] = 0;
    if (!vs || !vs->btsTerrain)
    {
        DWORD fvf = 0;
        m_real->GetFVF(&fvf);
        return m_terrainDebug >= 2 && (shader || (fvf & D3DFVF_POSITION_MASK) != D3DFVF_XYZRHW);
    }
    DWORD blend = FALSE, alphaTest = FALSE;
    m_real->GetRenderState(D3DRS_ALPHABLENDENABLE, &blend);
    m_real->GetRenderState(D3DRS_ALPHATESTENABLE, &alphaTest);
    if (m_terrainDebug == 1)
    {
        m_real->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
        m_real->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        hr = draw();
        m_real->SetRenderState(D3DRS_ALPHABLENDENABLE, blend);
        m_real->SetRenderState(D3DRS_ALPHATESTENABLE, alphaTest);
        return true;
    }
    // The layer's colour, by its blend sheet (s0), in the order the sheets are first seen; logged once each.
    IDirect3DBaseTexture9* sheet = nullptr;
    m_real->GetTexture(0, &sheet);
    static const D3DCOLOR kColours[12] = {0xFF2060E0, 0xFF20C040, 0xFFE0C020, 0xFF00C0C0, 0xFFE06020, 0xFF8040E0,
                                          0xFF808080, 0xFFE02060, 0xFF60E0A0, 0xFF206020, 0xFFA0A0FF, 0xFF603010};
    auto found = m_debugSheets.find(sheet);
    if (found == m_debugSheets.end())
    {
        found = m_debugSheets.emplace(sheet, static_cast<int>(m_debugSheets.size())).first;
        D3DSURFACE_DESC d = {};
        if (sheet && sheet->GetType() == D3DRTYPE_TEXTURE)
            static_cast<IDirect3DTexture9*>(sheet)->GetLevelDesc(0, &d);
        Log::Write("terrain debug: blend sheet %s (%ux%u) drawn as colour %d (%06x)", Ptr(sheet).c_str(), d.Width,
                   d.Height, found->second, static_cast<unsigned>(kColours[found->second % 12] & 0xFFFFFF));
    }
    if (sheet)
        sheet->Release();
    const D3DCOLOR colour = kColours[found->second % 12];
    if (m_terrainDebug == 4)
    {
        m_shadows.debugFlat[0] = ((colour >> 16) & 255) / 255.0f;
        m_shadows.debugFlat[1] = ((colour >> 8) & 255) / 255.0f;
        m_shadows.debugFlat[2] = (colour & 255) / 255.0f;
        m_shadows.debugFlat[3] = 1;
        return false;  // drawn by our terrain shader (Shadows::DrawReceiver), which sets c24
    }
    // mtxWorldViewProj (c0-c3, a column each) as the fixed-function projection, world and view the identity.
    float c[16];
    m_real->GetVertexShaderConstantF(0, c, 4);
    D3DMATRIX proj, identity = {}, oldWorld, oldView, oldProj;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            proj.m[i][j] = c[j * 4 + i];
    identity._11 = identity._22 = identity._33 = identity._44 = 1;
    m_real->GetTransform(D3DTS_WORLD, &oldWorld);
    m_real->GetTransform(D3DTS_VIEW, &oldView);
    m_real->GetTransform(D3DTS_PROJECTION, &oldProj);
    IDirect3DPixelShader9* ps = nullptr;
    m_real->GetPixelShader(&ps);
    const D3DRENDERSTATETYPE states[4] = {D3DRS_LIGHTING, D3DRS_FOGENABLE, D3DRS_TEXTUREFACTOR, D3DRS_SPECULARENABLE};
    DWORD oldStates[4];
    for (int i = 0; i < 4; ++i)
        m_real->GetRenderState(states[i], &oldStates[i]);
    const D3DTEXTURESTAGESTATETYPE stage0[6] = {D3DTSS_COLOROP, D3DTSS_COLORARG1, D3DTSS_ALPHAOP, D3DTSS_ALPHAARG1,
                                                D3DTSS_TEXCOORDINDEX, D3DTSS_TEXTURETRANSFORMFLAGS};
    DWORD old0[6], old1[2];
    for (int i = 0; i < 6; ++i)
        m_real->GetTextureStageState(0, stage0[i], &old0[i]);
    m_real->GetTextureStageState(1, D3DTSS_COLOROP, &old1[0]);
    m_real->GetTextureStageState(1, D3DTSS_ALPHAOP, &old1[1]);

    m_real->SetVertexShader(nullptr);
    m_real->SetPixelShader(nullptr);
    m_real->SetTransform(D3DTS_WORLD, &identity);
    m_real->SetTransform(D3DTS_VIEW, &identity);
    m_real->SetTransform(D3DTS_PROJECTION, &proj);
    m_real->SetRenderState(D3DRS_LIGHTING, FALSE);
    m_real->SetRenderState(D3DRS_FOGENABLE, FALSE);
    m_real->SetRenderState(D3DRS_SPECULARENABLE, FALSE);
    m_real->SetRenderState(D3DRS_TEXTUREFACTOR, colour);
    m_real->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    m_real->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TFACTOR);
    m_real->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    m_real->SetTextureStageState(0, D3DTSS_ALPHAARG1, m_terrainDebug == 3 ? D3DTA_TEXTURE : D3DTA_TFACTOR);
    m_real->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
    m_real->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    m_real->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    m_real->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    if (m_terrainDebug == 2)
    {
        m_real->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
        m_real->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    }
    hr = draw();
    m_real->SetRenderState(D3DRS_ALPHABLENDENABLE, blend);
    m_real->SetRenderState(D3DRS_ALPHATESTENABLE, alphaTest);
    m_real->SetTextureStageState(1, D3DTSS_COLOROP, old1[0]);
    m_real->SetTextureStageState(1, D3DTSS_ALPHAOP, old1[1]);
    for (int i = 0; i < 6; ++i)
        m_real->SetTextureStageState(0, stage0[i], old0[i]);
    for (int i = 0; i < 4; ++i)
        m_real->SetRenderState(states[i], oldStates[i]);
    m_real->SetTransform(D3DTS_WORLD, &oldWorld);
    m_real->SetTransform(D3DTS_VIEW, &oldView);
    m_real->SetTransform(D3DTS_PROJECTION, &oldProj);
    m_real->SetPixelShader(ps);
    if (ps)
        ps->Release();
    m_real->SetVertexShader(shader);  // the game's (it holds its own reference)
    return true;
}

bool ProxyDevice::HiddenModel()
{
    IDirect3DBaseTexture9* base = nullptr;
    if (FAILED(m_real->GetTexture(0, &base)) || !base)
        return false;
    const bool hidden = m_hiddenModels.Contains(base);
    base->Release();
    if (hidden && !m_hiddenLogged)
    {
        m_hiddenLogged = true;
        Log::Write("terrain tiles: plot stamps on: models drawn with a PlotStamps<n>HideModels texture left out");
    }
    return hidden;
}

template <class Draw>
HRESULT ProxyDevice::Dispatch(Draw draw)
{
    // [terrain tiles] PlotStamps<n>HideModels: not drawn at all (nor their shadows) while the stamps stand in for them.
    if (m_hideModels && PlotStampsOn() && HiddenModel())
        return D3D_OK;
    if (m_terrainDebug)
    {
        HRESULT hr = D3D_OK;
        if (TerrainDebug(draw, hr))
            return hr;
    }
    // Timing: all of this draw's handling (the game's own plain draw is taken off below).
    struct DrawTimer
    {
        Perf& perf;
        double start = Perf::Now();
        ~DrawTimer() { perf.AddDraw(Perf::Now() - start); }
    } drawTimer{m_perf};
    // Water detection must happen before the water draw itself; the ghost and reflection redraws reuse the game's
    // state right after its draw.
    const ShaderInfo* vs = nullptr;
    bool fixedFunction = false;
    if (m_refl.enabled || m_water.enabled || m_shadows.enabled || m_light.enabled || m_aniso || m_borders.enabled ||
        m_haze.enabled || m_areaBorders.enabled)
    {
        IDirect3DVertexShader9* shader = nullptr;
        m_real->GetVertexShader(&shader);
        if (shader)
        {
            auto it = m_registry.shaders.find(shader);
            if (it != m_registry.shaders.end())
                vs = &it->second;
            shader->Release();
        }
        else
            fixedFunction = true;
    }
    if (vs && vs->btsWater && m_frameWaterDraws == 0 && !m_seaReplay.empty() && m_refl.TargetIsBackBuffer())
        ReplaySeaModels();  // last frame's sea resources, before the first water draw as ships are
    if (!m_deferred.empty() && m_frameWaterDraws > 0 && !(vs && vs->btsWater))
        ReplayDeferred();  // the water is done: the held-back selection decals go on top of it
    // A fixed-function draw's vertex blending and FVF, read once: nothing below changes them before the game's draw.
    DWORD ffBlend = D3DVBF_DISABLE, ffFvf = 0;
    if (fixedFunction)
    {
        m_real->GetRenderState(D3DRS_VERTEXBLEND, &ffBlend);
        m_real->GetFVF(&ffFvf);
    }
    // Anisotropic filtering: the draw's linearly filtered textures (stages 0-7) for this draw and its redraws, back to
    // linear when Dispatch returns. Not for the interface's pre-transformed fixed-function draws (flat on the screen,
    // where it changes nothing).
    struct FilterScope
    {
        IDirect3DDevice9* dev;
        DWORD stages = 0, oldMax[8] = {};
        ~FilterScope()
        {
            for (DWORD s = 0; s < 8; ++s)
                if (stages & (1u << s))
                {
                    dev->SetSamplerState(s, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
                    dev->SetSamplerState(s, D3DSAMP_MAXANISOTROPY, oldMax[s]);
                }
        }
    } filterScope{m_real};
    if (m_aniso && (!fixedFunction || (ffFvf & D3DFVF_POSITION_MASK) != D3DFVF_XYZRHW))
        for (DWORD s = 0; s < 8; ++s)
        {
            IDirect3DBaseTexture9* t = nullptr;
            DWORD minFilter = 0;
            if (FAILED(m_real->GetTexture(s, &t)) || !t)
                continue;
            t->Release();
            if (SUCCEEDED(m_real->GetSamplerState(s, D3DSAMP_MINFILTER, &minFilter)) && minFilter == D3DTEXF_LINEAR &&
                SUCCEEDED(m_real->GetSamplerState(s, D3DSAMP_MAXANISOTROPY, &filterScope.oldMax[s])))
            {
                m_real->SetSamplerState(s, D3DSAMP_MINFILTER, D3DTEXF_ANISOTROPIC);
                m_real->SetSamplerState(s, D3DSAMP_MAXANISOTROPY, m_anisoMax);
                filterScope.stages |= 1u << s;
            }
        }
    // INI light colours for this draw and its redraws; the game's values go back when Dispatch returns.
    struct LightScope
    {
        Lighting& light;
        ~LightScope() { light.Restore(); }
    } lightScope{m_light};
    // Only the map: the interface's 3D views (the unit in the lower-left corner, its flag, the Civilopedia's models)
    // are drawn into textures of their own and keep the game's light, whatever the time of day on the map.
    const MainViewScope mainViewScope(m_real);  // every TargetIsMainView for this draw answered from it
    const bool mainView = mainViewScope.Main();
    if (m_light.enabled && fixedFunction && mainView)
    {
        // Ships' fixed-function parts are vertex-blended; units' rigid parts sit at their blob shadow, not under the
        // land's light; the rest of the lit fixed-function meshes are buildings and improvements.
        int group = kLightMech;
        if (ffBlend == D3DVBF_DISABLE)
        {
            float light[6];
            const bool lit = m_light.GameLight(light);
            group = m_shadows.UnitPart(ffFvf, lit ? light : nullptr) ? kLightUnit : kLightBuilding;
        }
        m_light.Apply(nullptr, nullptr, group);
    }
    if (vs && vs->btsTerrain && mainView)
        m_light.WorldDrawn();  // the light cycle's clock moves on
    if (vs && (vs->btsTerrain || vs->tree) && !Camera::Get() && mainView)
    {
        float camera[16];  // the main view's camera, for units whose shaders take it with their placement
        if (m_shadows.MainViewProj(vs, false, camera))
            Camera::Set(camera);
    }
    if (vs && vs->tree)
    {
        // Trees in a hill's shadow are darkened as the ground is (tree_lit.hlsl PSHills).
        m_light.treeHills = m_shadows.enabled && g_config.hillShadows && mainView ? m_terrain.HillTexture() : nullptr;
        memcpy(m_light.treeHillGrid, m_terrain.HillGrid(), sizeof(m_light.treeHillGrid));
        if (m_light.treeHillGrid[0] <= 0)
            m_light.treeHills = nullptr;
        m_light.treeHillDarkness = m_shadows.Darkness();
        memcpy(m_light.treeHillSun, m_light.SunDirection(), sizeof(m_light.treeHillSun));
    }
    if ((m_light.enabled || m_light.hidePaintedTreeShadows) && vs && mainView)
    {
        const ShaderInfo* gamePs = CurrentPixelShader();
        m_light.Apply(vs, gamePs, -1);  // may put the trees' own shaders in
        if (vs->btsTerrain)
        {
            IDirect3DBaseTexture9* lightmap = nullptr;
            m_real->GetTexture(2, &lightmap);
            m_light.CheckLightmap(lightmap);
            if (lightmap)
                lightmap->Release();
        }
    }
    // The pixel shader the draw goes out with, looked up once (after the light's, which may change it): nothing below
    // changes it before the game's draw.
    const ShaderInfo* drawPs = nullptr;
    bool drawPsKnown = false;
    auto pixelShader = [&] {
        if (!drawPsKnown)
            drawPs = CurrentPixelShader(), drawPsKnown = true;
        return drawPs;
    };
    const bool hills = m_shadows.enabled && g_config.hillShadows;
    if ((m_light.enabled || hills || m_water.enabled || m_areaBorders.enabled) && vs && vs->btsTerrain &&
        m_refl.TargetIsBackBuffer())
        m_terrain.Capture(*vs);  // heights from the terrain's vertex buffers: per-pixel lighting, hill shadows, the shore,
                                 // the area borders
    if (vs && vs->btsTerrain && m_trace.Active() && m_lightmapSavedFor != m_trace.Dir())
    {
        // Traces keep the terrain lightmap (BtS bakes it at map load), for working out how it was lit.
        IDirect3DBaseTexture9* lightmap = nullptr;
        m_real->GetTexture(2, &lightmap);
        if (SaveTextureBmp(lightmap, m_trace.Dir() + L"\\lightmap.bmp"))
            m_trace.Event("{\"ev\":\"lightmap_saved\"}");
        // ...and the terrain normals read so far (cell (x, y) = world (x, y) x spacing, wrapping; spacing in the log)
        if (m_terrain.SaveHeights(m_trace.Dir() + L"\\terrain_heights.bin"))
            m_trace.Event("{\"ev\":\"terrain_heights_saved\",\"cells\":" + std::to_string(m_terrain.Cells()) +
                          ",\"spacing\":" + std::to_string(m_terrain.Spacing()) + "}");
        if (RiverCutVersion() && m_terrain.SaveCuts(m_trace.Dir() + L"\\river_cuts.bin"))
            m_trace.Event("{\"ev\":\"river_cuts_saved\"," + RiverCutDescribe() + "}");
        if (m_terrain.SaveHeightTexture(m_trace.Dir() + L"\\height_texture.bin"))
            m_trace.Event("{\"ev\":\"height_texture_saved\",\"cut_version\":" + std::to_string(RiverCutVersion()) + "}");
        if (m_terrain.SaveHillBmp(m_trace.Dir() + L"\\hill_shadows.bmp"))
            m_trace.Event("{\"ev\":\"hill_shadows_saved\"}");
        // The shore the water's caustics use (red: distance to land, green: depth, alpha: known)
        IDirect3DTexture9* shore = m_water.ShoreWanted() ? m_terrain.ShoreTexture(m_refl.WaterHeight()) : nullptr;
        if (shore && SaveTextureBmp(shore, m_trace.Dir() + L"\\shore.bmp"))
            m_trace.Event("{\"ev\":\"shore_saved\"}");
        if (m_terrain.SaveBmp(m_trace.Dir() + L"\\terrain_normals.bmp"))
            m_trace.Event("{\"ev\":\"terrain_normals_saved\",\"spacing\":" + std::to_string(m_terrain.Spacing()) +
                          ",\"cells\":" + std::to_string(m_terrain.Cells()) + "}");
        if (lightmap)
            lightmap->Release();
        m_lightmapSavedFor = m_trace.Dir();
    }
    IDirect3DTexture9* normals = m_light.enabled && vs && vs->btsTerrain ? m_terrain.Texture() : nullptr;
    m_light.TerrainConstants(m_terrainLight, normals ? m_terrain.Spacing() : 0, m_terrain.Cells(),
                             m_effects && m_terrainShading > 0);
    m_shadows.terrainLight = m_light.enabled ? m_terrainLight : nullptr;
    m_shadows.terrainNormals = normals;
    m_shadows.shading[0] = m_terrainShading >= 1 ? 1.0f : 0.0f;
    m_shadows.shading[1] = m_terrainShading == 2 ? g_config.meshNormalStrength : 0.0f;
    // TerrainShading fine: the fine grid read while it's on, and its normals for the terrain shader (c32, s8)
    m_terrain.SetFine(m_effects && m_light.enabled && m_terrainShading == 3);
    IDirect3DTexture9* fine = normals && m_terrainShading == 3 ? m_terrain.FineTexture() : nullptr;
    m_shadows.fineNormals = fine;
    if (fine)
    {
        const float s = m_terrain.VertexSpacing(), cells = static_cast<float>(FineNormals::kCells);
        m_shadows.fineGrid[0] = 1.0f / (s * cells);
        m_shadows.fineGrid[1] = 0.5f / cells;
        m_shadows.fineGrid[2] = 1.0f / s;
        m_shadows.fineGrid[3] = 1.0f;
    }
    // BtS's heights are whole numbers, so a triangle's slope can be off by up to one height unit over one vertex step
    // (the terraces): the mesh's own slope is used only where it differs from the normals' by more (terrain_shadow.hlsl)
    m_shadows.shading[2] = m_terrain.VertexSpacing() > 0 ? 1.0f / m_terrain.VertexSpacing() : 0.36f;
    m_shadows.detailNormals = &m_detail;
    m_shadows.detailAxes = m_terrain.DetailAxes();
    m_shadows.decalLight = fixedFunction ? m_light.DecalLight() : nullptr;  // roads are drawn unlit
    m_shadows.floodLight = vs && Shadows::MaybeReceiver(*vs) ? m_light.DecalLight() : nullptr;  // ...and floodplains
    // (also for fixed-function draws: roads and river foam take the hill shadows through an extra texture stage)
    m_shadows.hillShadows = hills && (fixedFunction || (vs && Shadows::MaybeReceiver(*vs))) ? m_terrain.HillTexture()
                                                                                             : nullptr;
    if (m_terrain.Spacing() > 0)
    {
        m_shadows.terrainGrid[0] = 1.0f / (m_terrain.Spacing() * m_terrain.Cells());
        m_shadows.terrainGrid[1] = 0.5f / m_terrain.Cells();
    }
    memcpy(m_shadows.hillGrid, m_terrain.HillGrid(), sizeof(m_shadows.hillGrid));
    m_refl.BeforeDraw(vs);
    m_shadows.waterHeight = m_refl.WaterHeight();
    m_shadows.waterDrawn = m_refl.HeightFromWater();
    // A ship drawn as rigid fixed-function meshes (a model without a unit shader or vertex blending), which the water
    // takes in as it does the skinned ones. Only with water in view (last frame's), so that a frame without any
    // doesn't take every model near the water's height for a ship.
    const bool rigidShip = fixedFunction && m_waterLastFrame && m_frameWaterDraws == 0 &&
                           (m_water.enabled || m_refl.enabled) && RigidShipPart(ffBlend, ffFvf);
    if (m_water.enabled)
    {
        // Refraction: copy the screen at the first ship or water draw of the main scene, i.e. after the terrain (the
        // sea floor) and before anything that stands in the water.
        if (!m_water.SnapshotTaken())
        {
            bool shipOrWater = rigidShip;
            if (vs)
                shipOrWater = vs->btsWater || (vs->viewProj >= 0 && vs->worldBones >= 0);
            else if (fixedFunction && !shipOrWater)
                shipOrWater = ffBlend != D3DVBF_DISABLE && SkinnedLitFvf(ffFvf);
            if (shipOrWater && m_refl.TargetIsBackBuffer())
            {
                Perf::PartScope part(m_perf, Perf::kPartRefraction);
                m_water.SnapshotRefraction();
            }
        }
        if (vs && vs->btsWater && m_refl.TargetIsBackBuffer() && m_water.Ready())
        {
            m_water.shadowTexture = m_shadows.LitTexture();  // sun shadows on its surface, in its shader
            m_water.shadowMatrix = m_shadows.LitMatrix();
            m_water.shadowDarkness = m_shadows.Darkness();
            m_water.skyLight = m_light.SkyLight();
            // The shoreline: the shore (distance to land, depth) worked out from the terrain's heights for the
            // caustics (the glint's sun: NewLightFrame).
            m_water.shoreTexture = m_water.ShoreWanted() ? m_terrain.ShoreTexture(m_refl.WaterHeight()) : nullptr;
            if (m_terrain.Spacing() > 0)
            {
                m_water.shoreGrid[0] = 1.0f / (m_terrain.Spacing() * m_terrain.Cells());
                m_water.shoreGrid[1] = 0.5f / m_terrain.Cells();
            }
            const ShaderInfo* ps = pixelShader();
            Perf::PartScope part(m_perf, Perf::kPartWater);
            HRESULT hr = m_water.Draw(*vs, ps, m_refl.enabled ? m_refl.Texture() : nullptr, m_refl.WaterHeight(),
                                      [&] { return draw(); });
            ++m_frameWaterDraws;
            if (m_trace.Active())
                m_trace.Event("{\"ev\":\"water\"}");
            return hr;
        }
    }
    if (m_shadows.enabled || m_light.enabled || m_shadows.riverGlint > 0 || m_shadows.riverShimmer > 0)
    {
        if (m_shadows.enabled && fixedFunction && m_shadows.BlobShadow() && g_config.hideBlobShadows)
        {
            ++m_frameBlobsSkipped;
            if (m_trace.Active())
                m_trace.Event("{\"ev\":\"blob_shadow_skipped\"}");
            return D3D_OK;
        }
        // BtS's painted building shadows: hidden while the buildings cast real ones.
        if (m_shadows.enabled && fixedFunction && g_config.buildingShadows && m_shadows.PaintedShadow())
        {
            ++m_framePaintedSkipped;
            if (m_trace.Active())
                m_trace.Event("{\"ev\":\"painted_shadow_skipped\"}");
            return D3D_OK;
        }
        HRESULT hr = D3D_OK;
        if (vs && Shadows::MaybeReceiver(*vs))
        {
            const ShaderInfo* ps = pixelShader();
            Perf::PartScope part(m_perf, Perf::kPartTerrain);
            if (m_shadows.DrawReceiver(*vs, ps, [&] { return draw(); }, hr))
            {
                if (m_trace.Active())
                    m_trace.Event("{\"ev\":\"shadowed_receiver\"}");
                return hr;
            }
            part.Drop();
        }
        if (fixedFunction && m_shadows.DrawDecal([&] { return draw(); }, hr))
        {
            if (m_trace.Active())
                m_trace.Event("{\"ev\":\"shadowed_decal\"}");
            return hr;
        }
        // Unlit effects in the map (dust, a sandstorm's glow) that a mod has listed: scaled by the change of light.
        if (fixedFunction && mainView && m_light.DrawEffect([&] { return draw(); }, hr))
        {
            if (m_trace.Active())
                m_trace.Event("{\"ev\":\"lit_effect\"}");
            return hr;
        }
    }
    // [water] CoastWaves=0: the coast waves aren't drawn at all, with the water on or off.
    if (m_effects && !g_config.coastWaves && vs && Waves::IsWave(*vs, pixelShader()))
    {
        if (m_trace.Active())
            m_trace.Event("{\"ev\":\"coast_wave_skipped\"}");
        return D3D_OK;
    }
    const double gameDrawStart = Perf::Now();
    // The coast waves (with the water on): our copy of their shader, for the opacity over time their models can carry,
    // draped over the terrain so the foam runs up the beach.
    HRESULT hr = D3D_OK;
    const bool wave = m_water.enabled && vs && Waves::IsWave(*vs, pixelShader());
    if (wave)
    {
        m_waves.heightTexture = m_terrain.HeightTexture();  // draped over the terrain's heights
        m_waves.heightSpacing = m_terrain.Spacing();
        m_waves.heightCells = m_terrain.Cells();
        m_waves.light = m_light.DecalLight();  // the foam in the light now, as the roads
    }
    // The culture borders over terrain finer than BtS's own ([debug] TerrainVertsPerPlot): lifted onto it and moved
    // towards the camera, so its finer relief doesn't rise through them.
    const bool anyBorder = !wave && (m_borders.enabled || m_haze.enabled) && vs && Borders::IsBorder(*vs, pixelShader());
    const bool border = anyBorder && m_borders.enabled;
    if (border)
    {
        m_borders.heightTexture = m_terrain.HeightTexture();
        m_borders.heightSpacing = m_terrain.Spacing();
        m_borders.heightCells = m_terrain.Cells();
    }
    // [textures] ModelsUnderBorders: a listed model on the map, under the borders' tint (BorderHaze).
    const bool underBorders = m_haze.enabled && !wave && !anyBorder && m_refl.TargetIsBackBuffer() && m_haze.Listed();
    // [textures] AreaBorderTextures: the settler's city-site guide (fixed-function, flat beneath the hills, depth test
    // off) laid over the terrain's heights and depth tested.
    const bool areaBorder = m_areaBorders.enabled && fixedFunction && mainView && m_indexed.valid && !underBorders &&
                            m_areaBorders.Listed();
    bool areaDrawn = false;
    if (underBorders)
        hr = m_haze.DrawUnder([&] { return draw(); });
    else if (areaBorder && m_areaBorders.Draw(m_terrain, m_indexed.type, m_indexed.base, m_indexed.minVertex,
                                              m_indexed.numVertices, m_indexed.start, m_indexed.count, hr))
        areaDrawn = true;
    else if (!(wave && m_waves.Draw([&] { return draw(); }, hr)) && !(border && m_borders.Draw([&] { return draw(); }, hr)))
    {
        Perf::PartScope part(m_perf, Perf::kPartGame);
        hr = draw();
    }
    if (areaBorder && m_trace.Active())
    {
        const Drape::Stats& st = m_areaBorders.LastStats();
        char buf[200];
        snprintf(buf, sizeof(buf),
                 "{\"ev\":\"area_border\",\"draped\":%d,\"tris_in\":%u,\"tris_out\":%u,\"verts\":%u,\"cuts\":%u,"
                 "\"ground\":[%.2f,%.2f]}",
                 areaDrawn ? 1 : 0, areaDrawn ? st.trianglesIn : 0, areaDrawn ? st.trianglesOut : 0,
                 areaDrawn ? st.vertices : 0, areaDrawn ? st.cuts : 0, areaDrawn ? st.lowest : 0,
                 areaDrawn ? st.highest : 0);
        m_trace.Event(buf);
    }
    // ... and each border on the map drawn again, the same way, into the tint layer the listed models get laid over them.
    if (anyBorder && m_haze.enabled && m_refl.TargetIsBackBuffer())
    {
        m_haze.AddBorder([&] {
            HRESULT again = D3D_OK;
            if (!(border && m_borders.Draw([&] { return draw(); }, again)))
                draw();
        });
    }
    m_perf.AddGameDraw(Perf::Now() - gameDrawStart);
    if (vs && vs->btsWater)
        m_shadows.ShadeWater([&] { return draw(); });  // BtS's own water (Colonization's off): shadows on it too
    // Water on models (an oasis' pool): the water's ripples, sky and glint on top of BtS's own picture of it.
    if (fixedFunction && m_water.enabled && m_refl.TargetIsBackBuffer() && m_shadows.WaterSurface() && m_water.Ready())
    {
        m_water.shadowTexture = m_shadows.LitTexture();
        m_water.shadowMatrix = m_shadows.LitMatrix();
        m_water.shadowDarkness = m_shadows.Darkness();
        m_water.skyLight = m_light.SkyLight();
        if (m_water.DrawSurface([&] { return draw(); }) && m_trace.Active())
            m_trace.Event("{\"ev\":\"water_surface\"}");
    }
    Ghost(draw);
    if (m_refl.enabled && (vs || fixedFunction))
    {
        Perf::PartScope part(m_perf, Perf::kPartReflection);
        if (!m_refl.AfterDraw(vs, fixedFunction, [&] { draw(); }, 0, rigidShip))
            part.Drop();
        else if (m_trace.Active())
            m_trace.Event(std::string("{\"ev\":\"reflect\",\"path\":\"") + (vs ? "vs" : "ff") + "\"}");
    }
    // Below the surface: ships' and submarines' underwater parts into the refraction, before the water is drawn.
    if (m_water.enabled && m_frameWaterDraws == 0 && m_water.SnapshotTaken() && (vs || fixedFunction))
    {
        bool ship = rigidShip;
        if (vs)
            ship = vs->viewProj >= 0 && vs->worldBones >= 0;
        else if (!ship)
        {
            DWORD blend = D3DVBF_DISABLE, fvf = 0;
            m_real->GetRenderState(D3DRS_VERTEXBLEND, &blend);
            m_real->GetFVF(&fvf);
            ship = blend != D3DVBF_DISABLE && SkinnedLitFvf(fvf);
        }
        if (ship && m_refl.TargetIsBackBuffer() &&
            m_water.DrawSubmerged(vs, m_refl.WaterHeight(), [&] { draw(); }) && m_trace.Active())
            m_trace.Event("{\"ev\":\"submerged\"}");
    }
    if (m_shadows.enabled && (vs || fixedFunction))
        m_shadows.unitGround = UnitGround(vs);
    if (m_shadows.enabled && (vs || fixedFunction))
    {
        Perf::PartScope part(m_perf, Perf::kPartCasters);
        if (!m_shadows.AfterDraw(vs, fixedFunction, [&] { draw(); }))
            part.Drop();
        else if (m_trace.Active())
            m_trace.Event(std::string("{\"ev\":\"shadow_caster\",\"path\":\"") + (vs ? "vs" : "ff") + "\"}");
    }
    return hr;
}

bool ProxyDevice::DeferUntilAfterWater(bool indexed, D3DPRIMITIVETYPE type, INT base, UINT minVertex,
                                       UINT numVertices, UINT start, UINT count)
{
    // Only while the reflective, dynamic water will still be drawn this frame, and only BtS's selection effects
    // (circle, dot): fixed function, vertex-blended but unlit (no normals), blended, into the back buffer, at water
    // level.
    if (!m_water.enabled || !m_water.Ready() || m_frameWaterDraws > 0)
        return false;
    IDirect3DVertexShader9* vs = nullptr;
    IDirect3DPixelShader9* ps = nullptr;
    m_real->GetVertexShader(&vs);
    m_real->GetPixelShader(&ps);
    bool shaders = vs || ps;
    if (vs)
        vs->Release();
    if (ps)
        ps->Release();
    DWORD blend = D3DVBF_DISABLE, fvf = 0, alpha = FALSE;
    m_real->GetRenderState(D3DRS_VERTEXBLEND, &blend);
    m_real->GetRenderState(D3DRS_ALPHABLENDENABLE, &alpha);
    m_real->GetFVF(&fvf);
    D3DMATRIX world;
    if (shaders || blend == D3DVBF_DISABLE || !fvf || (fvf & D3DFVF_NORMAL) || !alpha ||
        FAILED(m_real->GetTransform(D3DTS_WORLDMATRIX(0), &world)) || world._43 > m_refl.WaterHeight() + 8.0f ||
        !m_refl.TargetIsBackBuffer())
        return false;
    DeferredDraw d = {};
    d.state = TakeStateBlock(d.lightGen);
    if (!d.state)
        return false;
    for (int i = 0; i < 4; ++i)
        m_real->GetTransform(D3DTS_WORLDMATRIX(i), &d.worlds[i]);
    d.indexed = indexed;
    d.type = type;
    d.base = base;
    d.minVertex = minVertex;
    d.numVertices = numVertices;
    d.start = start;
    d.count = count;
    m_deferred.push_back(d);
    ++m_frameDeferred;
    if (m_trace.Active())
        m_trace.Event("{\"ev\":\"deferred_after_water\"}");
    return true;
}

void ProxyDevice::ReplayDeferred()
{
    if (m_deferred.empty())
        return;
    if (!m_replayState)
    {
        ULONG before = DeviceRefs(m_real);
        if (FAILED(m_real->CreateStateBlock(D3DSBT_ALL, &m_replayState)))
        {
            DropDeferred();
            return;
        }
        m_deferRefs += DeviceRefs(m_real) - before;
    }
    m_replayState->Capture();
    D3DMATRIX worlds[4];
    for (int i = 0; i < 4; ++i)
        m_real->GetTransform(D3DTS_WORLDMATRIX(i), &worlds[i]);
    for (DeferredDraw& d : m_deferred)
    {
        d.state->Apply();
        // BtS draws these without a depth test before the ship, which then covers them. Drawn after the ship and the
        // water, they test against the depth there (without writing it): hidden where the hull is in front, as in
        // BtS, on top of the water.
        m_real->SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE);
        m_real->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
        m_real->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
        for (int i = 0; i < 4; ++i)
            m_real->SetTransform(D3DTS_WORLDMATRIX(i), &d.worlds[i]);
        if (d.indexed)
            m_real->DrawIndexedPrimitive(d.type, d.base, d.minVertex, d.numVertices, d.start, d.count);
        else
            m_real->DrawPrimitive(d.type, d.start, d.count);
    }
    m_replayState->Apply();
    for (int i = 0; i < 4; ++i)
        m_real->SetTransform(D3DTS_WORLDMATRIX(i), &worlds[i]);
    if (m_trace.Active())
        m_trace.Event("{\"ev\":\"replayed_after_water\",\"draws\":" + std::to_string(m_deferred.size()) + "}");
    ReleaseDeferredBlocks();
}

void ProxyDevice::ReleaseDeferredBlocks()
{
    if (m_deferred.empty())
        return;
    for (DeferredDraw& d : m_deferred)
        ReturnStateBlock(d.state, d.lightGen);
    m_deferred.clear();
}

void ProxyDevice::DropDeferred()
{
    ReleaseDeferredBlocks();
    ReleaseSeaDraws(m_seaHeld);
    ReleaseSeaDraws(m_seaReplay);
    TrimStateBlocks(true);
    if (m_replayState)
    {
        ULONG before = DeviceRefs(m_real);
        m_replayState->Release();  // also a state block: must go before Reset
        m_replayState = nullptr;
        ULONG after = DeviceRefs(m_real);
        m_deferRefs -= (std::min)(m_deferRefs, before - after);
    }
}

IDirect3DStateBlock9* ProxyDevice::TakeStateBlock(uint32_t& lightGen)
{
    while (!m_blockPool.empty())
    {
        const PooledBlock p = m_blockPool.back();
        m_blockPool.pop_back();
        if (p.lightGen == m_lightGen && SUCCEEDED(p.block->Capture()))
        {
            lightGen = p.lightGen;
            return p.block;
        }
        ReleaseStateBlock(p.block);  // made before a light slot the game has used since
    }
    IDirect3DStateBlock9* block = nullptr;
    const ULONG before = DeviceRefs(m_real);
    if (FAILED(m_real->CreateStateBlock(D3DSBT_ALL, &block)) || !block)
        return nullptr;
    m_deferRefs += DeviceRefs(m_real) - before;
    lightGen = m_lightGen;
    return block;
}

void ProxyDevice::ReturnStateBlock(IDirect3DStateBlock9* block, uint32_t lightGen)
{
    if (block)
        m_blockPool.push_back({block, lightGen, true});
}

void ProxyDevice::ReleaseStateBlock(IDirect3DStateBlock9* block)
{
    const ULONG before = DeviceRefs(m_real);
    block->Release();
    const ULONG after = DeviceRefs(m_real);
    m_deferRefs -= (std::min)(m_deferRefs, before - after);
}

void ProxyDevice::TrimStateBlocks(bool all)
{
    // A pooled block still holds what it last captured (the game's textures and buffers): not kept past a frame that
    // didn't use it, so it keeps nothing alive for longer than the held draws themselves did.
    size_t kept = 0;
    for (PooledBlock& p : m_blockPool)
        if (!all && p.used)
        {
            p.used = false;
            m_blockPool[kept++] = p;
        }
        else
            ReleaseStateBlock(p.block);
    m_blockPool.resize(kept);
}

// Where a skinned model stands: its first bone's origin. Steam's BtS shaders take world-space bones; older builds take
// the model's own, its placement in SkinWorldViewProj (camera x placement), recovered with this frame's camera.
static bool ModelOrigin(IDirect3DDevice9* dev, const ShaderInfo& vs, float* out)
{
    float rows[12];
    if (FAILED(dev->GetVertexShaderConstantF(static_cast<UINT>(vs.worldBones), rows, 3)))
        return false;
    const float bone[4] = {rows[3], rows[7], rows[11], 1};
    if (!vs.skinWorldViewProj)
    {
        memcpy(out, bone, 3 * sizeof(float));
        return true;
    }
    const float* camera = Camera::Get();
    float reg[16];
    double inv[16];
    if (!camera || FAILED(dev->GetVertexShaderConstantF(static_cast<UINT>(vs.viewProj), reg, 4)) ||
        !mat::Invert(camera, inv))
        return false;
    double p[4] = {};
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
        {
            double placement = 0;
            for (int k = 0; k < 4; ++k)
                placement += inv[i * 4 + k] * reg[k * 4 + j];
            p[i] += placement * bone[j];
        }
    if (std::fabs(p[3]) < 1e-9)
        return false;
    for (int i = 0; i < 3; ++i)
        out[i] = static_cast<float>(p[i] / p[3]);
    return true;
}

// The height a skinned model casts from: the terrain under it, less the margin trees and buildings have, or -1e30 if
// unknown (a sandworm's mound goes solidly under the sand: more would shade the ground round it, on the sunward side
// too). The lower of the terrain under its first bone and under the last blob: a unit
// with no blob leaves another's, and a first bone's origin can swing well off the model, but the lower one only ever
// clips less.
// A ship's rigid fixed-function mesh, before the frame's first water draw (BtS draws ships after the terrain and
// before the water): not vertex-blended, lit (normals), writing depth, into the map, and placed where a ship is, its
// origin from a little below the water's height to well above it (masts). Unit models without a unit shader or bones
// are drawn this way, as are skinned ones the game skins itself.
bool ProxyDevice::RigidShipPart(DWORD blend, DWORD fvf)
{
    DWORD zwrite = FALSE;
    D3DMATRIX world;
    m_real->GetRenderState(D3DRS_ZWRITEENABLE, &zwrite);
    if (blend != D3DVBF_DISABLE || (fvf & D3DFVF_POSITION_MASK) != D3DFVF_XYZ || !(fvf & D3DFVF_NORMAL) || !zwrite ||
        !m_refl.TargetIsBackBuffer() || FAILED(m_real->GetTransform(D3DTS_WORLD, &world)))
        return false;
    const float dz = world._43 - m_refl.WaterHeight();
    return dz > -60.0f && dz < 150.0f;
}

float ProxyDevice::UnitGround(const ShaderInfo* vs)
{
    const float kMargin = 2.0f;
    float origin[3];
    if (vs)
    {
        if (vs->viewProj < 0 || vs->worldBones < 0 || !ModelOrigin(m_real, *vs, origin))
            return -1e30f;
    }
    else
    {
        DWORD blend = D3DVBF_DISABLE;
        D3DMATRIX bone;
        m_real->GetRenderState(D3DRS_VERTEXBLEND, &blend);
        if (blend == D3DVBF_DISABLE || FAILED(m_real->GetTransform(D3DTS_WORLDMATRIX(0), &bone)))
            return -1e30f;
        origin[0] = bone._41, origin[1] = bone._42;
    }
    float ground = m_terrain.GroundAt(origin[0], origin[1]);
    if (const float* blob = m_shadows.Anchor())
        ground = std::fmin(ground, m_terrain.GroundAt(blob[0], blob[1]));  // ignores a NaN (terrain not read)
    return std::isnan(ground) ? -1e30f : ground - kMargin;
}

void ProxyDevice::KeepSeaModel(bool indexed, D3DPRIMITIVETYPE type, INT base, UINT minVertex, UINT numVertices,
                               UINT start, UINT count)
{
    // Only after this frame's (Colonization's) water is in the map.
    if (!m_water.enabled || !m_water.Ready() || m_frameWaterDraws == 0 || !Camera::Get() || !m_refl.TargetIsBackBuffer())
        return;
    // Solid (depth-writing: not the wave rings around fish and whales, which float on the water) and drawn as ships
    // are: a unit shader, or fixed-function vertex blending with normals. Where it stands: its first bone, or its
    // first world matrix.
    DWORD zwrite = FALSE;
    m_real->GetRenderState(D3DRS_ZWRITEENABLE, &zwrite);
    if (!zwrite)
        return;
    float pos[3];
    IDirect3DVertexShader9* shader = nullptr;
    m_real->GetVertexShader(&shader);
    if (shader)
    {
        auto it = m_registry.shaders.find(shader);
        shader->Release();
        if (it == m_registry.shaders.end() || it->second.viewProj < 0 || it->second.worldBones < 0 ||
            !ModelOrigin(m_real, it->second, pos))
            return;
    }
    else
    {
        DWORD blend = D3DVBF_DISABLE, fvf = 0;
        D3DMATRIX world;
        m_real->GetRenderState(D3DRS_VERTEXBLEND, &blend);
        m_real->GetFVF(&fvf);
        if (blend == D3DVBF_DISABLE || !SkinnedLitFvf(fvf) || FAILED(m_real->GetTransform(D3DTS_WORLDMATRIX(0), &world)))
            return;
        pos[0] = world._41, pos[1] = world._42, pos[2] = world._43;
    }
    // Over the sea: the terrain under it lies below the water (not read there yet: left alone).
    if (!(m_terrain.GroundAt(pos[0], pos[1]) < m_refl.WaterHeight() - 1.0f))
        return;
    // Its buffers must still hold it next frame: not dynamic ones, which the game fills again as it goes.
    for (UINT s = 0; s < 2; ++s)
    {
        IDirect3DVertexBuffer9* vb = nullptr;
        UINT offset = 0, stride = 0;
        if (FAILED(m_real->GetStreamSource(s, &vb, &offset, &stride)) || !vb)
        {
            if (s == 0)
                return;
            continue;
        }
        D3DVERTEXBUFFER_DESC d = {};
        vb->GetDesc(&d);
        vb->Release();
        if (d.Usage & D3DUSAGE_DYNAMIC)
            return;
    }
    if (indexed)
    {
        IDirect3DIndexBuffer9* ib = nullptr;
        if (FAILED(m_real->GetIndices(&ib)) || !ib)
            return;
        D3DINDEXBUFFER_DESC d = {};
        ib->GetDesc(&d);
        ib->Release();
        if (d.Usage & D3DUSAGE_DYNAMIC)
            return;
    }
    SeaDraw s = {};
    s.draw.state = TakeStateBlock(s.draw.lightGen);
    if (!s.draw.state)
        return;
    for (int i = 0; i < 4; ++i)
        m_real->GetTransform(D3DTS_WORLDMATRIX(i), &s.draw.worlds[i]);
    m_real->GetTransform(D3DTS_VIEW, &s.view);
    m_real->GetTransform(D3DTS_PROJECTION, &s.projection);
    memcpy(s.camera, Camera::Get(), sizeof(s.camera));
    s.draw.indexed = indexed;
    s.draw.type = type;
    s.draw.base = base;
    s.draw.minVertex = minVertex;
    s.draw.numVertices = numVertices;
    s.draw.start = start;
    s.draw.count = count;
    m_seaHeld.push_back(s);
    ++m_frameSeaModels;
    if (m_trace.Active())
        m_trace.Event(std::string("{\"ev\":\"sea_model_held\",\"path\":\"") + (shader ? "vs" : "ff") + "\"}");
}

void ProxyDevice::ReplaySeaModels()
{
    std::vector<SeaDraw> draws;
    draws.swap(m_seaReplay);
    if (!m_replayState)
    {
        ULONG before = DeviceRefs(m_real);
        if (FAILED(m_real->CreateStateBlock(D3DSBT_ALL, &m_replayState)))
        {
            ReleaseSeaDraws(draws);
            return;
        }
        m_deferRefs += DeviceRefs(m_real) - before;
    }
    m_replayState->Capture();
    D3DMATRIX worlds[4], view, projection;
    for (int i = 0; i < 4; ++i)
        m_real->GetTransform(D3DTS_WORLDMATRIX(i), &worlds[i]);
    m_real->GetTransform(D3DTS_VIEW, &view);
    m_real->GetTransform(D3DTS_PROJECTION, &projection);
    const float* now = Camera::Get();
    // The refraction's copy of the sea floor first, as at a ship (Dispatch).
    if (m_water.enabled && !m_water.SnapshotTaken())
    {
        Perf::PartScope part(m_perf, Perf::kPartRefraction);
        m_water.SnapshotRefraction();
    }
    // A unit away from the surface: a model lying on the water (clams) mustn't flicker in and out of either at it.
    const float margin = 1.0f, h = m_refl.WaterHeight();
    for (SeaDraw& s : draws)
    {
        DeferredDraw& d = s.draw;
        d.state->Apply();
        for (int i = 0; i < 4; ++i)
            m_real->SetTransform(D3DTS_WORLDMATRIX(i), &d.worlds[i]);
        m_real->SetTransform(D3DTS_VIEW, &s.view);
        // Through this frame's camera (the view may have moved since): the draw's clip space carried from that
        // frame's camera to this one's by fix = now x then^-1.
        float fix[16], inv[16];
        const bool moved = now && mat::Invert(s.camera, inv);
        if (moved)
            mat::Mul(now, inv, fix);
        D3DMATRIX proj = s.projection;
        const ShaderInfo* vs = nullptr;
        IDirect3DVertexShader9* shader = nullptr;
        m_real->GetVertexShader(&shader);
        if (shader)
        {
            auto it = m_registry.shaders.find(shader);
            shader->Release();
            if (it == m_registry.shaders.end())
                continue;
            vs = &it->second;
            if (moved && vs->viewProj >= 0)
            {
                const UINT reg = static_cast<UINT>(vs->viewProj);
                float vp[16];
                m_real->GetVertexShaderConstantF(reg, vp, 4);
                mat::Mul(fix, vp, vp);
                m_real->SetVertexShaderConstantF(reg, vp, 4);
            }
        }
        else if (moved)
        {
            // Row vectors (clip = p x VIEW x PROJECTION, the transpose of register form): PROJECTION x fix^T.
            for (int i = 0; i < 4; ++i)
                for (int j = 0; j < 4; ++j)
                    proj.m[i][j] = s.projection.m[i][0] * fix[j * 4 + 0] + s.projection.m[i][1] * fix[j * 4 + 1] +
                                   s.projection.m[i][2] * fix[j * 4 + 2] + s.projection.m[i][3] * fix[j * 4 + 3];
        }
        m_real->SetTransform(D3DTS_PROJECTION, &proj);
        // In this frame's light, as the game's draw gets it (Dispatch), then into the reflection and the refraction
        // only: the map itself has it from the game's own draw, after the water.
        if (m_light.enabled)
            m_light.Apply(vs, vs ? CurrentPixelShader() : nullptr, vs ? -1 : kLightMech);
        auto redraw = [&] {
            if (d.indexed)
                m_real->DrawIndexedPrimitive(d.type, d.base, d.minVertex, d.numVertices, d.start, d.count);
            else
                m_real->DrawPrimitive(d.type, d.start, d.count);
        };
        if (m_refl.enabled && m_refl.AfterDraw(vs, !vs, redraw, margin) && m_trace.Active())
            m_trace.Event(std::string("{\"ev\":\"reflect\",\"path\":\"") + (vs ? "vs" : "ff") + "\",\"sea\":1}");
        if (m_water.enabled && m_water.DrawSubmerged(vs, h - margin, redraw) && m_trace.Active())
            m_trace.Event("{\"ev\":\"submerged\",\"sea\":1}");
        m_light.Restore();
    }
    m_replayState->Apply();
    for (int i = 0; i < 4; ++i)
        m_real->SetTransform(D3DTS_WORLDMATRIX(i), &worlds[i]);
    m_real->SetTransform(D3DTS_VIEW, &view);
    m_real->SetTransform(D3DTS_PROJECTION, &projection);
    if (m_trace.Active())
        m_trace.Event("{\"ev\":\"sea_models_replayed\",\"draws\":" + std::to_string(draws.size()) + "}");
    ReleaseSeaDraws(draws);
}

void ProxyDevice::ReleaseSeaDraws(std::vector<SeaDraw>& draws)
{
    if (draws.empty())
        return;
    for (SeaDraw& s : draws)
        ReturnStateBlock(s.draw.state, s.draw.lightGen);
    draws.clear();
}

const ShaderInfo* ProxyDevice::CurrentPixelShader()
{
    IDirect3DPixelShader9* shader = nullptr;
    m_real->GetPixelShader(&shader);
    if (!shader)
        return nullptr;
    auto it = m_registry.shaders.find(shader);
    shader->Release();
    return it != m_registry.shaders.end() ? &it->second : nullptr;
}

HRESULT ProxyDevice::DrawPrimitive(D3DPRIMITIVETYPE PrimitiveType, UINT StartVertex, UINT PrimitiveCount)
{
    CountDraw(PrimitiveCount);
    if (m_trace.Active())
    {
        char buf[128];
        snprintf(buf, sizeof(buf), "\"prim\":\"%s\",\"start\":%u,\"count\":%u", PrimName(PrimitiveType), StartVertex,
                 PrimitiveCount);
        m_trace.Draw(m_real, "DP", buf);
    }
    if (m_effects && DeferUntilAfterWater(false, PrimitiveType, 0, 0, 0, StartVertex, PrimitiveCount))
        return D3D_OK;
    if (m_effects)
        KeepSeaModel(false, PrimitiveType, 0, 0, 0, StartVertex, PrimitiveCount);
    return Dispatch([&] { return m_real->DrawPrimitive(PrimitiveType, StartVertex, PrimitiveCount); });
}

HRESULT ProxyDevice::DrawIndexedPrimitive(D3DPRIMITIVETYPE PrimitiveType, INT BaseVertexIndex, UINT MinVertexIndex,
                                          UINT NumVertices, UINT startIndex, UINT primCount)
{
    CountDraw(primCount);
    if (m_trace.Active())
    {
        char buf[192];
        snprintf(buf, sizeof(buf),
                 "\"prim\":\"%s\",\"base\":%d,\"minv\":%u,\"numv\":%u,\"start\":%u,\"count\":%u",
                 PrimName(PrimitiveType), BaseVertexIndex, MinVertexIndex, NumVertices, startIndex, primCount);
        m_trace.Draw(m_real, "DIP", buf);
        m_trace.Vertices(m_real, PrimitiveType, BaseVertexIndex, MinVertexIndex, NumVertices, startIndex, primCount);
    }
    if (m_effects &&
        DeferUntilAfterWater(true, PrimitiveType, BaseVertexIndex, MinVertexIndex, NumVertices, startIndex, primCount))
        return D3D_OK;
    if (m_effects)
        KeepSeaModel(true, PrimitiveType, BaseVertexIndex, MinVertexIndex, NumVertices, startIndex, primCount);
    m_indexed = {true, PrimitiveType, BaseVertexIndex, MinVertexIndex, NumVertices, startIndex, primCount};
    const HRESULT hr = Dispatch([&] {
        return m_real->DrawIndexedPrimitive(PrimitiveType, BaseVertexIndex, MinVertexIndex, NumVertices, startIndex,
                                            primCount);
    });
    m_indexed.valid = false;
    return hr;
}

HRESULT ProxyDevice::DrawPrimitiveUP(D3DPRIMITIVETYPE PrimitiveType, UINT PrimitiveCount,
                                     CONST void* pVertexStreamZeroData, UINT VertexStreamZeroStride)
{
    CountDraw(PrimitiveCount);
    if (m_trace.Active())
    {
        char buf[128];
        snprintf(buf, sizeof(buf), "\"prim\":\"%s\",\"count\":%u,\"stride\":%u", PrimName(PrimitiveType),
                 PrimitiveCount, VertexStreamZeroStride);
        m_trace.Draw(m_real, "DPUP", buf);
    }
    return Dispatch(
        [&] { return m_real->DrawPrimitiveUP(PrimitiveType, PrimitiveCount, pVertexStreamZeroData, VertexStreamZeroStride); });
}

HRESULT ProxyDevice::DrawIndexedPrimitiveUP(D3DPRIMITIVETYPE PrimitiveType, UINT MinVertexIndex, UINT NumVertices,
                                            UINT PrimitiveCount, CONST void* pIndexData, D3DFORMAT IndexDataFormat,
                                            CONST void* pVertexStreamZeroData, UINT VertexStreamZeroStride)
{
    CountDraw(PrimitiveCount);
    if (m_trace.Active())
    {
        char buf[160];
        snprintf(buf, sizeof(buf), "\"prim\":\"%s\",\"minv\":%u,\"numv\":%u,\"count\":%u,\"ibfmt\":%u,\"stride\":%u",
                 PrimName(PrimitiveType), MinVertexIndex, NumVertices, PrimitiveCount, IndexDataFormat,
                 VertexStreamZeroStride);
        m_trace.Draw(m_real, "DIPUP", buf);
    }
    return Dispatch([&] {
        return m_real->DrawIndexedPrimitiveUP(PrimitiveType, MinVertexIndex, NumVertices, PrimitiveCount, pIndexData,
                                              IndexDataFormat, pVertexStreamZeroData, VertexStreamZeroStride);
    });
}
