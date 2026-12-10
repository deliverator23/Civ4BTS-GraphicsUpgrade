// Light colours from GraphicsUpgrade.ini instead of BtS's light files (SunLight.nif, UnitLight.nif, mechlight.nif,
// TerrainLight.nif). BtS hands its light colours to the shaders as named constants, so they are swapped per draw:
//   units (TCiv4Skinning*)         f3UnitLightDiffuse, f3UnitAmbientColor, f3UnitLightDir
//   mech units and ships (Civ4Mech) f3MechLightDiffuse, f3MechAmbientColor, f3MechLightDir
//   rivers (River_Shader P1)        f3SunLightDiffuse, f3SunAmbientColor (BtS: SunLight.nif)
// The terrain's light is baked into a lightmap when a map loads; our terrain shader (terrain_shadow.hlsl) re-lights
// it. BtS bakes texel = (ambient + sun x amount) / 2 with its SunLight colours, so amount = (2 x texel - baked
// ambient) / baked sun, then the texel becomes (INI ambient + INI sun x amount) / 2. With the terrain colours equal
// to the baked ones the lightmap is used exactly as baked.
// Units and ships can be lit from the shadows' sun direction (so their shading matches their shadows) or from an INI
// direction.
// Trees: BtS's tree vertex shader is unlit (colour 1); tree draws get our copy with lighting (tree_lit.hlsl).
// Fixed-function lit draws (buildings, improvements, ships' fixed-function parts, units' rigid parts) get the
// group's colours through Direct3D's lights, the way BtS sets them (its D3DRS_AMBIENT is white and each light
// carries its own ambient): each enabled directional light's diffuse and specular = sun, its ambient = ambient, and
// its direction. A colour left unset keeps the game's own.
// Direct3D's lighting stops at 1, so with a sun and ambient adding up past it whatever faces the sun is lit to its
// texture's colour at any hour. [lighting] BuildingLightRange (above 1) gives the Building group's draws (buildings,
// improvements, resources) room above that, as BtS gives the terrain: their lights and emissive colour at 1 / range,
// and a texture stage after the draw's own multiplying it by range (Headroom).
#pragma once
#include "assets.h"
#include "common.h"
#include "trace.h"

#include <algorithm>
#include <functional>
#include <unordered_set>
#include <vector>

class Lighting
{
public:
    explicit Lighting(IDirect3DDevice9* device);
    ~Lighting() { ReleaseAll(); }

    bool enabled = false;

    // Before a draw: put the INI colours into the shaders' light constants, the tree shader or the fixed-function
    // lights (remembering the game's). ffGroup: the group of a fixed-function draw (LightGroup), or -1.
    void Apply(const ShaderInfo* vs, const ShaderInfo* ps, int ffGroup);
    // After the draw (and its redraws): the game's values back.
    void Restore();
    // Pixel shader constants c11-c18 for terrain_shadow.hlsl: baked ambient, 1 / baked sun, ambient, sun,
    // (1 = re-light), towards the new sun, towards the baked sun, normal map (scale, offset, on). normalSpacing: the
    // terrain normal map's world units per texel (0 = no normal map), normalCells its size. fromNormals: [lighting]
    // TerrainShading normals or mesh, which need the normal map (and the re-light) even with the sun where BtS baked it.
    void TerrainConstants(float* out32, float normalSpacing, UINT normalCells, bool fromNormals = false) const;
    // Once per lightmap texture: log how well BtS's bake matches "ambient + sun x amount" (the re-light's assumption).
    void CheckLightmap(IDirect3DBaseTexture9* lightmap);
    void ReleaseAll();  // our tree shader
    // A light slot the game has enabled (any index: BtS uses 9 and up). The fixed-function override looks at these.
    void NoteLightSlot(DWORD index)
    {
        if (std::find(m_slots.begin(), m_slots.end(), index) == m_slots.end())
            m_slots.push_back(index);
    }
    // The game's colours on a lit fixed-function draw, before Apply changes them: the first enabled directional light's
    // diffuse (3 floats) and ambient (3). False: lighting off, or no such light.
    bool GameLight(float* colours);
    // Once per frame: where the light cycle is now (LightCycleOn).
    void NewFrame();
    const float* CycleSun() const { return m_cycleSun; }
    const float* CycleAmbient() const { return m_cycleAmbient; }
    std::string Describe() const;  // the cycle's colours now, for the log
    // Set each frame: sun shadows are on, so BtS's painted tree shadows go (our tree vertex shader drops them, with
    // BtS's own unlit colours when the lighting is off).
    bool hidePaintedTreeShadows = false;
    // Hill shadows on the trees, set before each draw: the hill mask (null: none), its mapping (world xy -> uv: scale,
    // x offset, y offset), the darkness now, and the sun the mask was made for (the way it travels). With a mask, BtS's
    // tree pixel shader is swapped for ours (tree_lit.hlsl PSHills), which darkens trees standing in a hill's shadow.
    IDirect3DTexture9* treeHills = nullptr;
    float treeHillGrid[3] = {};
    float treeHillDarkness = 0;
    float treeHillSun[3] = {0, 0, -1};
    bool cyclePaused = false;  // the light cycle stands still (LightCycleToggleKey)
    // The map's terrain was drawn this frame. The cycle's clock only moves on through frames that show the world, so
    // menus and loading screens don't use up the day (the game opens at LightCycleStartStep).
    void WorldDrawn() { m_worldThisFrame = true; }
    // For the log: whether the cycle is being applied, and where it is.
    bool CycleActive() const { return m_cycleActive; }
    double CyclePos() const { return m_cyclePos; }
    // The sun's travel direction now: the cycle's (sun path, angles or directions) or [shadows] SunDirection.
    // Shadows, hill shadows and everything lit "from the shadows' sun" use it.
    const float* SunDirection() const { return m_cycleDirActive ? m_cycleDir : g_config.sunDirection; }
    // How dark shadows are now, as a fraction of their settings: the cycle's sun brightness over its brightest
    // (ShadowsFollowSun), else 1.
    float ShadowScale() const { return m_shadowScale; }
    // The tint of the sky reflected in the water: the ambient now (the terrain's: AmbientColour, the light cycle's,
    // or TerrainAmbient) over the light cycle's own midday ambient while the cycle sets it, else over Colonization's
    // own (89,103,133); squared (the water works in squared colours); 1 with the lighting off. So the reflected sky
    // follows the light: as it is at the cycle's midday, darker at night, green under a green ambient.
    const float* SkyLight();
    // The water's sun now (for its glint): the Water group's, turning to MoonGlint at night while the light cycle runs.
    // Null: none set (the water keeps Colonization's own).
    const float* WaterSun();
    // Unlit fixed-function ground decals (roads, cart paths, river foam: BtS draws them at their texture's colour,
    // whatever the light) take the terrain's change of light: the light on flat ground now over the light BtS baked
    // into the terrain, per channel (0 to 2). Null: no change (the lighting off, or the terrain lit as baked).
    const float* DecalLight();
    // Effects that take the light ([lighting] LitEffectTextures): a blended, unlit fixed-function draw in the map
    // (particles: dust, smoke, a sandstorm's glow) is drawn scaled by DecalLight, as the ground under it is, through
    // a spare texture stage. Unlit: lighting off, or an emissive-only material. Additive and alpha-blended draws only
    // (source alpha or one, onto one or inverse source alpha); multiply-blended ones (a sandstorm's shade) already
    // scale the lit ground, and are left alone. Not pre-transformed or orthographic draws (the interface), and only
    // into the map (the caller's MainViewScope). False if it doesn't apply (the caller then draws it as usual).
    bool DrawEffect(const std::function<HRESULT()>& draw, HRESULT& hr);
    // A texture was just created at this address (see Shadows::ForgetTexture).
    void ForgetTexture(const void* texture)
    {
        m_effectTextures.Forget(texture);
        m_groundLitTextures.Forget(texture);
    }
    ULONG InternalRefs() const { return m_internalRefs; }

    // A group's sun / ambient colour: the cycle's for groups without their own *Sun / *Ambient key while it runs,
    // else the INI's.
    bool CyclesSun(int g) const { return m_cycleActive && !g_config.lightCycle.empty() && !g_config.lightSunOwn[g]; }
    bool CyclesAmbient(int g) const
    {
        return m_cycleActive && !g_config.lightCycleAmbient.empty() && !g_config.lightAmbientOwn[g];
    }
    bool SunSet(int g) const { return g_config.lightSunSet[g] || CyclesSun(g); }
    const float* Sun(int g) const { return CyclesSun(g) ? m_cycleSun : g_config.lightSun[g]; }
    bool AmbientSet(int g) const { return g_config.lightAmbientSet[g] || CyclesAmbient(g); }
    const float* Ambient(int g) const { return CyclesAmbient(g) ? m_cycleAmbient : g_config.lightAmbient[g]; }

private:
    void Set(bool vs, int reg, const float* rgb);
    bool Direction(int group, float* dir) const;  // false = keep the game's direction
    bool EnsureTreeShader();
    bool EnsureTreeHillsShader();
    void ApplyFixedFunction(int group);
    bool UnlitEffect();  // DrawEffect's tests of the draw's state
    // One more texture stage multiplying the colour by light (per channel, 0 to 2): the first unused stage, if no stage
    // before it reads the texture factor (false, nothing changed, if there's none). EndScaled puts the game's back.
    // what/logged: for the first one's log line.
    struct ScaledStage
    {
        bool on = false, next = false;
        DWORD stage = 0, states[8] = {}, nextColor = 0, nextAlpha = 0, factor = 0;
        IDirect3DBaseTexture9* texture = nullptr;  // one reference while on
    };
    bool BeginScaled(const float* light, ScaledStage& s, const char* what, bool& logged);
    void EndScaled(ScaledStage& s);
    // A ship's unlit fixed-function part (the sails): vertex-blended, lighting on but no light enabled, so drawn at its
    // texture's colour. Apply scales it by DecalLight, as the effects are, so it follows the light cycle.
    bool UnlitShipPart();
    // Ships and vehicles whose texture stages never read the lit colour (Civ4Mech.fx's TCiv4MechNonShader: texture,
    // team colour through the texture factor, damage decal): one more stage, the first unused, multiplying by it, as
    // BtS's shader version lights them. light (a sail with no light on, whose stages use the texture factor so that
    // BeginScaled can't): the lit colour made the change of light instead (the material's emissive at half, the stage
    // doubling). False (nothing changed) if a stage reads the lit colour already, there's no directional light on
    // (light null), the draw is additive, or no stage is free. EndLitStage in Restore puts the game's back.
    // ownLight (a sail with no light on, with the Mech colours set): a directional light of our own (kOwnLight) with the
    // Mech group's colours and direction for the draw, so it's lit as BtS's shader lights ships, sun on the side
    // facing it.
    bool BeginLitStage(const float* light, bool ownLight = false);
    void EndLitStage();
    static const DWORD kOwnLight = 63;  // a light slot BtS doesn't use
    struct LitStage
    {
        bool on = false, next = false, material = false, ownLight = false, hadLight = false;
        DWORD stage = 0, states[8] = {}, nextColor = 0, nextAlpha = 0, colorVertex = 0, normalize = 0;
        BOOL oldEnable = FALSE;
        IDirect3DBaseTexture9* texture = nullptr;  // one reference while on
        D3DMATERIAL9 saved = {};
        D3DLIGHT9 oldLight = {};
    } m_litStage;
    bool m_loggedLitMech = false, m_loggedLitSail = false, m_loggedOwnLight = false;
    // Stage 0 holds one of GroundLitTextures.
    bool GroundLit();
    // BuildingLightRange: the stage multiplying the draw by range after its own (the first unused), the material's
    // emissive and D3DRS_AMBIENT at 1 / range, the game's values kept for RestoreHeadroom. False (nothing changed) if
    // it doesn't apply: a pixel shader, the lights adding nothing (an unlit effect: DrawEffect's), an emissive colour
    // from the vertices (it can't be scaled down), no stage reading the lit colour, or no stage free.
    // ground (range 2): instead of that stage, stage 0's texture x light becomes texture + light - 0.5, the terrain's
    // colour + light with the light at half strength, so a coloured light takes as much off a dark texture as off the
    // ground around it. False unless stage 0 is texture x lit colour.
    bool Headroom(float range, bool ground);
    void RestoreHeadroom();
    // EmissiveFollowsLight: a lit model's emissive colour (not from its vertices, and with a diffuse or ambient colour
    // for the lights to light, so not an effect's glow), under a directional light, times DecalLight. After Headroom,
    // so on top of its 1 / range. The game's material back in Restore.
    void FollowEmissive();
    bool m_emissiveOn = false, m_loggedEmissive = false;
    D3DMATERIAL9 m_emissiveMaterial = {};

    struct Saved
    {
        bool vs;
        UINT reg;
        float value[4];
    };
    IDirect3DDevice9* m_dev;
    Saved m_saved[12] = {};
    int m_count = 0;
    IDirect3DVertexShader9* m_treeVs = nullptr;  // tree_lit.hlsl
    IDirect3DVertexShader9* m_gameVs = nullptr;  // the game's tree shader while ours is bound (one reference)
    IDirect3DPixelShader9* m_treeHillsPs = nullptr;  // tree_lit.hlsl PSHills
    IDirect3DPixelShader9* m_gamePs = nullptr;       // the game's tree pixel shader while ours is bound (one reference)
    IDirect3DBaseTexture9* m_gameTex6 = nullptr;     // ...and what it had on sampler 6 (one reference)
    DWORD m_gameSamp6[8] = {};
    bool m_treeHillsFailed = false;
    ULONG m_internalRefs = 0;
    bool m_treeFailed = false;
    struct SavedLight
    {
        DWORD index;
        D3DLIGHT9 light;
    };
    SavedLight m_lights[8] = {};
    int m_lightCount = 0;
    struct SavedHeadroom
    {
        bool on;
        DWORD stage, states[8], nextColor, nextAlpha, factor, ambient;
        IDirect3DBaseTexture9* texture;
        D3DMATERIAL9 material;
    } m_headroom = {};
    bool m_loggedHeadroom = false, m_loggedGroundLit = false;
    std::vector<DWORD> m_slots;  // light slots the game has enabled
    bool m_cycleActive = false;
    float m_cycleSun[3] = {}, m_cycleAmbient[3] = {}, m_cycleDir[3] = {};
    bool m_cycleDirActive = false;
    float m_shadowScale = 1.0f;
    float m_brightestSun = -1;  // the brightest sun keyframe's brightness (computed once)
    float m_skyLight[3] = {1, 1, 1};
    float m_waterSun[3] = {};
    float m_decalLight[3] = {};
    LARGE_INTEGER m_last = {}, m_frequency = {};
    double m_cycleSeconds = 0;  // time the cycle has run (it stands still while paused or with the lighting off)
    bool m_worldThisFrame = false;
    bool m_loggedCycle = false;
    bool m_loggedFixedSun = false;  // the sun path's fixed sun (cycle not running) logged
    int m_loggedStep = -1;   // the last whole step logged
    double m_cyclePos = 0;   // where the cycle is, 0 .. step count
    std::unordered_set<const void*> m_checked;
    TextureList m_effectTextures;  // LitEffectTextures
    TextureList m_groundLitTextures;  // GroundLitTextures
    DWORD m_maxStages = 0;         // texture stages the device can blend (0 = not asked yet)
    bool m_loggedEffect = false;
    bool m_loggedShipPart = false;
    ScaledStage m_shipPart;  // a ship's unlit part's stage, from Apply until Restore
    void TerrainLight() const;  // m_terrainBase and the flags below, for the light now
    // TerrainConstants' part that depends only on the light, worked out once per frame (NewFrame) and lighting state.
    uint32_t m_frame = 0;
    mutable uint32_t m_terrainFrame = ~0u;
    mutable bool m_terrainEnabled = false, m_terrainSame = false, m_terrainTurned = false;
    mutable float m_terrainBase[32] = {};
};
