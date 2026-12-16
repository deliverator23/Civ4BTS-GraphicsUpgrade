// Timing for the log: what GraphicsUpgrade costs, averaged over the frames between the log's frame lines.
//
// CPU: the time spent handling the game's draws, less the game's own plain draws within it, plus GraphicsUpgrade's
// work at each Present; and the frame time. GPU: GraphicsUpgrade's own whole passes (the hill shadow mask, the
// shadow blur), with timestamp queries read back a few frames later so nothing waits for the GPU. Where the driver
// has no timestamp queries, only the CPU side is reported.
//
// Also GPU time a frame by kind of draw (Part: the terrain, the water, ...), each draw bracketed by timestamps and the
// spans summed over the frame. Only one frame in kPartEvery is timed this way, so the timestamps' own cost stays
// small. The spans of single draws overlap a little as the GPU works on several at once: a guide to where the time
// goes, not exact.
#pragma once
#include "common.h"

#include <string>
#include <vector>

class Perf
{
public:
    explicit Perf(IDirect3DDevice9* device);
    ~Perf() { ReleaseAll(); }

    static double Now();  // seconds (QueryPerformanceCounter)

    // CPU time, in seconds: handling one of the game's draws (all of it), the game's own plain draw within it, and
    // GraphicsUpgrade's work at a Present.
    void AddDraw(double seconds) { m_drawSeconds += seconds; }
    void AddGameDraw(double seconds) { m_gameDrawSeconds += seconds; }
    void AddPresent(double seconds) { m_presentSeconds += seconds; }

    // GPU passes, bracketed by Begin and End within one frame.
    enum Pass
    {
        kHillMask,
        kShadowBlur,
        kPasses
    };
    void Begin(Pass pass) { Stamp(pass, 0); }
    void End(Pass pass) { Stamp(pass, 1); }
    void Cancel(Pass pass);  // bracketed, but the pass didn't run after all

    // Kinds of draws timed on the GPU, summed over a frame.
    enum Part
    {
        kPartTerrain,     // the ground drawn with our shaders (Shadows::DrawReceiver)
        kPartWater,       // the reflective water (Water::Draw)
        kPartReflection,  // models redrawn into the reflection (Reflection::AfterDraw)
        kPartCasters,     // models drawn into the sun's depth (Shadows::AfterDraw)
        kPartRefraction,  // the screen copied for the water's refraction
        kPartGame,        // BtS's own draws, unchanged
        kParts
    };
    int BeginPart(Part part);                    // a token for EndPart; -1 when this frame isn't timed
    void EndPart(int token, bool keep = true);   // keep false: the draw didn't happen after all
    class PartScope
    {
    public:
        PartScope(Perf& perf, Part part) : m_perf(perf), m_token(perf.BeginPart(part)) {}
        ~PartScope() { m_perf.EndPart(m_token, m_keep); }
        void Drop() { m_keep = false; }
        PartScope(const PartScope&) = delete;
        PartScope& operator=(const PartScope&) = delete;

    private:
        Perf& m_perf;
        int m_token;
        bool m_keep = true;
    };
    // A new hill shadow mask, and why (TerrainNormals::kHill* bits: first, new terrain, sun, darkness, view).
    void CountHillBuild(int why)
    {
        ++m_hillBuilds;
        for (int b = 0; b < kHillWhys; ++b)
            m_hillWhy[b] += (why >> b) & 1;
    }
    // Reading new terrain and updating the textures from it (TerrainNormals::TakeStats), once a frame.
    void AddTerrain(double readSeconds, double uploadSeconds, double uploadBytes)
    {
        m_terrainRead += readSeconds, m_terrainUpload += uploadSeconds, m_terrainBytes += uploadBytes;
    }

    void EndFrame();    // just before the game's Present
    void StartFrame();  // just after it
    void Flush();       // wait for the GPU results still out (before a Reset, and at the end)
    // "frame time ...; CPU ...; GPU ..." for the frames since the last call, which starts a new count.
    std::string Summary();

    void ReleaseAll();  // the queries (before a Reset, and at the end); made again on use
    ULONG InternalRefs() const { return m_internalRefs; }

private:
    static const int kRing = 4;  // frames in flight: a frame's queries are read kRing frames later
    static const int kPartEvery = 8;      // one frame in this many has its parts timed
    static const int kPartStamps = 1024;  // timestamps a slot may use for them
    struct Span
    {
        int part, q0, q1;  // part -1: dropped
    };
    struct Slot
    {
        IDirect3DQuery9 *disjoint = nullptr, *frequency = nullptr, *stamps[kPasses][2] = {};
        bool issued[kPasses][2] = {}, pending = false;
        IDirect3DQuery9* partStamps[kPartStamps] = {};  // made as needed
        int partMade = 0, partUsed = 0;
        bool parts = false;  // this frame's parts are timed
        std::vector<Span> spans;
    };
    int NextPartStamp(Slot& slot);  // an issued timestamp's index, or -1
    void Stamp(Pass pass, int end);
    bool EnsureQueries();
    void Collect(Slot& slot, bool wait);

    IDirect3DDevice9* m_dev;
    Slot m_slots[kRing];
    int m_slot = 0;
    bool m_tried = false, m_gpu = false, m_inFrame = false;
    bool m_noTimestamps = false;  // the driver has none: not tried again
    ULONG m_internalRefs = 0;
    double m_lastPresent = 0, m_frameSeconds = 0, m_worstFrame = 0;
    unsigned m_frames = 0, m_hillBuilds = 0;
    static const int kHillWhys = 5;
    unsigned m_hillWhy[kHillWhys] = {};
    double m_terrainRead = 0, m_terrainUpload = 0, m_terrainBytes = 0;
    double m_drawSeconds = 0, m_gameDrawSeconds = 0, m_presentSeconds = 0;
    double m_gpuMs[kPasses] = {};
    unsigned m_gpuCount[kPasses] = {};
    unsigned m_partTick = 0, m_partFrames = 0;  // frames counted / timed with parts (and read back)
    double m_partMs[kParts] = {};
    unsigned m_partDraws[kParts] = {};
};
