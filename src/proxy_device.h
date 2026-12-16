// IDirect3DDevice9 wrapper: the effects (water, reflection, shadows, lighting) and the debug tools (log, shader dumps,
// frame traces, ghost).
#pragma once
#include "area_borders.h"
#include "common.h"
#include "d3d9_forward.h"
#include "detail_normals.h"
#include "water.h"
#include "waves.h"
#include "borders.h"
#include "border_haze.h"
#include "reflection.h"
#include "lighting.h"
#include "perf.h"
#include "shadows.h"
#include "terrain_normals.h"
#include "trace.h"

#include <unordered_map>
#include <unordered_set>
#include <vector>

class ProxyD3D9;

class ProxyDevice : public Device9Forward
{
public:
    ProxyDevice(IDirect3DDevice9* real, ProxyD3D9* parent);

    // The wrapper shares the real object's reference count and deletes itself when that reaches zero.
    STDMETHOD(QueryInterface)(REFIID riid, void** ppvObj) override;
    STDMETHOD_(ULONG, AddRef)() override { return m_real->AddRef(); }
    STDMETHOD_(ULONG, Release)() override;
    STDMETHOD(GetDirect3D)(IDirect3D9** ppD3D9) override;

    // Frame boundaries and device lifetime
    STDMETHOD(Reset)(D3DPRESENT_PARAMETERS* pPresentationParameters) override;
    STDMETHOD(Present)(CONST RECT* pSourceRect, CONST RECT* pDestRect, HWND hDestWindowOverride,
                       CONST RGNDATA* pDirtyRegion) override;
    STDMETHOD(BeginScene)() override;
    STDMETHOD(EndScene)() override;

    // Resource creation (logged always)
    STDMETHOD(CreateTexture)(UINT Width, UINT Height, UINT Levels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool,
                             IDirect3DTexture9** ppTexture, HANDLE* pSharedHandle) override;
    STDMETHOD(CreateVertexBuffer)(UINT Length, DWORD Usage, DWORD FVF, D3DPOOL Pool,
                                  IDirect3DVertexBuffer9** ppVertexBuffer, HANDLE* pSharedHandle) override;
    STDMETHOD(CreateCubeTexture)(UINT EdgeLength, UINT Levels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool,
                                 IDirect3DCubeTexture9** ppCubeTexture, HANDLE* pSharedHandle) override;
    STDMETHOD(CreateRenderTarget)(UINT Width, UINT Height, D3DFORMAT Format, D3DMULTISAMPLE_TYPE MultiSample,
                                  DWORD MultisampleQuality, BOOL Lockable, IDirect3DSurface9** ppSurface,
                                  HANDLE* pSharedHandle) override;
    STDMETHOD(CreateDepthStencilSurface)(UINT Width, UINT Height, D3DFORMAT Format, D3DMULTISAMPLE_TYPE MultiSample,
                                         DWORD MultisampleQuality, BOOL Discard, IDirect3DSurface9** ppSurface,
                                         HANDLE* pSharedHandle) override;
    STDMETHOD(CreateVertexShader)(CONST DWORD* pFunction, IDirect3DVertexShader9** ppShader) override;
    STDMETHOD(CreatePixelShader)(CONST DWORD* pFunction, IDirect3DPixelShader9** ppShader) override;
    STDMETHOD(CreateVertexDeclaration)(CONST D3DVERTEXELEMENT9* pVertexElements,
                                       IDirect3DVertexDeclaration9** ppDecl) override;

    // Render-target traffic (trace events)
    STDMETHOD(SetRenderTarget)(DWORD RenderTargetIndex, IDirect3DSurface9* pRenderTarget) override;
    STDMETHOD(SetDepthStencilSurface)(IDirect3DSurface9* pNewZStencil) override;
    STDMETHOD(Clear)(DWORD Count, CONST D3DRECT* pRects, DWORD Flags, D3DCOLOR Color, float Z,
                     DWORD Stencil) override;
    STDMETHOD(StretchRect)(IDirect3DSurface9* pSourceSurface, CONST RECT* pSourceRect,
                           IDirect3DSurface9* pDestSurface, CONST RECT* pDestRect,
                           D3DTEXTUREFILTERTYPE Filter) override;
    STDMETHOD(UpdateSurface)(IDirect3DSurface9* pSourceSurface, CONST RECT* pSourceRect,
                             IDirect3DSurface9* pDestinationSurface, CONST POINT* pDestPoint) override;
    STDMETHOD(GetRenderTargetData)(IDirect3DSurface9* pRenderTarget, IDirect3DSurface9* pDestSurface) override;
    STDMETHOD(ColorFill)(IDirect3DSurface9* pSurface, CONST RECT* pRect, D3DCOLOR color) override;
    STDMETHOD(SetClipPlane)(DWORD Index, CONST float* pPlane) override;
    STDMETHOD(SetVertexShaderConstantI)(UINT StartRegister, CONST int* pConstantData, UINT Vector4iCount) override;
    STDMETHOD(SetVertexShaderConstantB)(UINT StartRegister, CONST BOOL* pConstantData, UINT BoolCount) override;
    // Fixed-function lights, logged (distinct values once)
    STDMETHOD(SetLight)(DWORD Index, CONST D3DLIGHT9* pLight) override;
    // Which light slots the game uses (BtS's are 9 and up), for the lighting's fixed-function override
    STDMETHOD(LightEnable)(DWORD Index, BOOL Enable) override;
    STDMETHOD(SetRenderState)(D3DRENDERSTATETYPE State, DWORD Value) override;

    // Draws
    STDMETHOD(DrawPrimitive)(D3DPRIMITIVETYPE PrimitiveType, UINT StartVertex, UINT PrimitiveCount) override;
    STDMETHOD(DrawIndexedPrimitive)(D3DPRIMITIVETYPE PrimitiveType, INT BaseVertexIndex, UINT MinVertexIndex,
                                    UINT NumVertices, UINT startIndex, UINT primCount) override;
    STDMETHOD(DrawPrimitiveUP)(D3DPRIMITIVETYPE PrimitiveType, UINT PrimitiveCount,
                               CONST void* pVertexStreamZeroData, UINT VertexStreamZeroStride) override;
    STDMETHOD(DrawIndexedPrimitiveUP)(D3DPRIMITIVETYPE PrimitiveType, UINT MinVertexIndex, UINT NumVertices,
                                      UINT PrimitiveCount, CONST void* pIndexData, D3DFORMAT IndexDataFormat,
                                      CONST void* pVertexStreamZeroData, UINT VertexStreamZeroStride) override;

private:
    void NewLightFrame();
    void RegisterShader(const char* kind, const void* shader, const DWORD* function);
    void CountDraw(UINT primitives);
    // Debug ghost: if the draw just made was a unit/ship draw, issue it again shifted by the ghost offset.
    template <class Redraw> void Ghost(Redraw redraw);
    // Every draw goes through here: water detection, the game's draw, then the ghost and reflection redraws.
    template <class Draw> HRESULT Dispatch(Draw draw);
    bool HiddenModel();  // the draw's texture is one of PlotStamps<n>HideModels (Dispatch skips it while stamps are on)
    // [debug] TerrainDebug: true if it took the draw (drew it its own way, or left it out), with the result in hr.
    template <class Draw> bool TerrainDebug(Draw& draw, HRESULT& hr);
    bool DrawingToBackBuffer();
    float UnitGround(const ShaderInfo* vs);
    bool RigidShipPart(DWORD blend, DWORD fvf);  // the draw's vertex blending and FVF
    const ShaderInfo* CurrentPixelShader();
    // Selection circles under ships: BtS draws them at water level before the water, so the reflective, dynamic water
    // would show them refracted beneath its surface. Such draws are held back and replayed straight after the water.
    bool DeferUntilAfterWater(bool indexed, D3DPRIMITIVETYPE type, INT base, UINT minVertex, UINT numVertices,
                              UINT start, UINT count);
    void ReplayDeferred();
    void ReleaseDeferredBlocks();  // the held-back draws' state blocks
    void DropDeferred();           // those, the sea resources' and the replay state block (before Reset, at the end)
    // The held draws' state blocks (D3DSBT_ALL) come from a pool and go back to it, captured again rather than made
    // afresh for each draw each frame (CreateStateBlock is one of D3D9's dearest calls).
    IDirect3DStateBlock9* TakeStateBlock(uint32_t& lightGen);  // the device's state now, or nullptr
    void ReturnStateBlock(IDirect3DStateBlock9* block, uint32_t lightGen);
    void ReleaseStateBlock(IDirect3DStateBlock9* block);  // for good, keeping m_deferRefs right
    void TrimStateBlocks(bool all);  // at a Present: those unused through the frame (all: every one)
    // Sea resources (whales, fish, clams...): skinned models BtS draws after the water, over the sea, too late for the
    // water's reflection and its view under the surface, which ships (drawn before the water) are in. Each is drawn as
    // BtS draws it, and kept (KeepSeaModel) to be drawn into the next frame's reflection and refraction before that
    // frame's water (ReplaySeaModels), one frame late there.
    void KeepSeaModel(bool indexed, D3DPRIMITIVETYPE type, INT base, UINT minVertex, UINT numVertices, UINT start,
                      UINT count);
    void ReplaySeaModels();

    ProxyD3D9* m_parent;
    Registry m_registry;
    Trace m_trace;
    Reflection m_refl;
    Water m_water;
    Shadows m_shadows;
    Lighting m_light;
    Waves m_waves;  // coast waves drawn with our copy of their shader (opacity over time)
    Borders m_borders;  // culture borders over finer terrain ([debug] TerrainVertsPerPlot), our copy of their shader
    BorderHaze m_haze;  // models under the borders' tint ([textures] ModelsUnderBorders)
    AreaBorders m_areaBorders;  // the settler's city-site guide laid over the terrain ([textures] AreaBorderTextures)
    // The DrawIndexedPrimitive being dispatched (its arguments, for the area borders), valid only inside that Dispatch.
    struct IndexedDraw
    {
        bool valid = false;
        D3DPRIMITIVETYPE type = D3DPT_TRIANGLELIST;
        INT base = 0;
        UINT minVertex = 0, numVertices = 0, start = 0, count = 0;
    } m_indexed;
    TerrainNormals m_terrain;  // heights and normals read from the terrain's vertex buffers (per-pixel lighting)
    DetailNormals m_detail;    // the terrain detail textures' normal maps ([textures] DetailNormals)
    TextureList m_hiddenModels;  // [terrain tiles] PlotStamps<n>HideModels
    bool m_hideModels = false, m_hiddenLogged = false;
    int m_terrainDebug = 0;  // [debug] TerrainDebug, stepped by TerrainDebugKey
    bool m_terrainDebugKeyWasDown = false;
    std::unordered_map<const void*, int> m_debugSheets;  // TerrainDebug 2, 3: each blend sheet's colour, in order seen
    std::wstring m_frameSavedFor;                        // the trace folder the frame image was last saved into
    Perf m_perf;               // timing for the log
    float m_terrainLight[32] = {};  // Lighting::TerrainConstants for the shadows' terrain draws
    bool m_lightKeyWasDown = false;
    bool m_lightCycleKeyWasDown = false;
    // Comparison screenshots (CompareKey): step 1 copies the next frame as it is ("on"), then switches every effect
    // off for one frame; step 2 copies that frame ("off", plain BtS), switches the effects back and only then writes
    // both PNGs, so the two frames are one frame apart.
    int m_compareStep = 0;
    bool m_compareKeyWasDown = false;
    bool m_compareSaved[5] = {};  // reflection, water, shadows, lighting, anisotropic filtering as they were
    IDirect3DSurface9* m_compareShots[2] = {};  // on, off
    std::wstring m_comparePath;    // <output>\screenshots\<time>, + "_on.png" / "_off.png"
    std::unordered_set<uint64_t> m_loggedLights;  // fixed-function lights and ambients seen (logged once each)
    std::wstring m_lightmapSavedFor;  // trace folder the terrain lightmap was last saved into
    bool m_reflKeyWasDown = false, m_overlayKeyWasDown = false, m_waterKeyWasDown = false;
    bool m_waterNormalKeyWasDown = false;  // [water] NormalMapToggleKey
    bool m_shadowsKeyWasDown = false, m_shadowOverlayKeyWasDown = false;
    // Anisotropic filtering ([textures] Anisotropy): on, and the samples it uses (the INI's, capped by the card; 1 = none).
    bool m_aniso = false, m_anisoKeyWasDown = false;
    DWORD m_anisoMax = 1;
    bool m_detailKeyWasDown = false;  // DetailNormalsToggleKey
    bool m_shadingKeyWasDown = false;  // TerrainShadingToggleKey
    int m_terrainShading = 0;          // [lighting] TerrainShading now (0 baked, 1 normals, 2 mesh, 3 fine)
    uint32_t m_frameBlobsSkipped = 0, m_framePaintedSkipped = 0;
    struct DeferredDraw
    {
        IDirect3DStateBlock9* state;  // everything the draw used (D3DSBT_ALL), applied again to replay it
        uint32_t lightGen;            // m_lightGen when the block was made (TakeStateBlock)
        D3DMATRIX worlds[4];          // vertex-blend world matrices
        bool indexed;
        D3DPRIMITIVETYPE type;
        INT base;
        UINT minVertex, numVertices, start, count;
    };
    std::vector<DeferredDraw> m_deferred;
    struct SeaDraw
    {
        DeferredDraw draw;
        D3DMATRIX view, projection;  // fixed function's camera
        float camera[16];            // the main view's camera that frame (Camera::Get)
    };
    std::vector<SeaDraw> m_seaHeld, m_seaReplay;  // kept this frame / last frame, to draw at this frame's water
    uint32_t m_frameSeaModels = 0;
    void ReleaseSeaDraws(std::vector<SeaDraw>& draws);
    IDirect3DStateBlock9* m_replayState = nullptr;  // the game's state around a replay
    ULONG m_deferRefs = 0;  // device references held by those state blocks (see Release)
    struct PooledBlock
    {
        IDirect3DStateBlock9* block;
        uint32_t lightGen;
        bool used;  // taken since the last Present
    };
    std::vector<PooledBlock> m_blockPool;
    // A light slot the game hasn't used before bumps m_lightGen: Capture doesn't take in lights that didn't exist when
    // its block was made, so a pooled block from before is made again.
    std::vector<uint8_t> m_lightSlotsSeen;
    uint32_t m_lightGen = 0;
    void NoteLightSlot(DWORD index);
    uint32_t m_frameDeferred = 0;
    uint32_t m_frameWaterDraws = 0;
    bool m_waterLastFrame = false;  // the last frame drew water: rigid ship meshes are looked for (RigidShipPart)
    std::unordered_set<uint64_t> m_dumpedShaders;
    std::unordered_set<uint64_t> m_loggedDecls;
    UINT m_vsRegisters = 256;

    uint32_t m_frame = 0;
    bool m_keyWasDown = false;
    bool m_effects = false;  // effects allowed in this game (EffectsAllowed)
    bool m_ghost = false, m_ghostKeyWasDown = false;
    uint32_t m_frameGhosts = 0;
    std::wstring m_requestFile;  // <output>/<game>/trace.request starts a trace when it appears
    // Per-frame statistics, logged periodically
    uint32_t m_frameDraws = 0, m_frameRtSwitches = 0, m_framePrims = 0;
};
