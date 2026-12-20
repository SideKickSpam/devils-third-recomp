// The minimap: a floor plan of the area around the player, surveyed with the engine's own collision traces, the player
// and the HUD's objective marks (see minimap.h).
//
// Geometry: the level's collision is what the player walks on and bumps into, so the map asks the engine directly with
// UWorld::SingleLineCheck (the trace behind every UE3 collision query; ~6 us each). The area around the player is a grid of
// 100-unit cells, surveyed nearest first within a time budget per tick and kept for the level:
// - each cell's column: downward traces from 800 above the player's feet to 800 below, peeling one surface at a time,
//   record every walkable floor in it (street, room, rooftop), so other floors are known too;
// - walls: a trace at waist height from each cell's centre to its east and north neighbours' (for the floor the player is
//   on), blocked means a wall on that edge.
// Columns with nothing in them (not yet streamed in) are surveyed again after a few seconds. (A first version drew the
// navigation meshes, which only cover where the AI walks: corridors, rooftops and whole areas were missing.)
//
// Objectives: pc.myHUD.m_HudMovie.m_hudCanvas.m_canvasObject[k] of class DevilsThirdGfxMovieHudCanvasObject_Objective, its
// m_aryObjectSymbol (stObjectiveInfo: m_targetObject, m_offset; offsets from the struct's properties).
// The player: the pawn's Location, the view's yaw (the controller's Rotation; 65536 units a turn).
#include "minimap.h"

#include "../game_ui.h"
#include "../gpu/overlay.h"
#include "../guest.h"
#include "../log.h"
#include "../settings.h"
#include "../ue3.h"

#include <imgui.h>
#include <imgui_internal.h>  // (ImGui::RegisterUserTexture: the map's floor image)

#include <algorithm>
#include <memory>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace host::minimap
{
namespace
{
constexpr float CellSize = 100.0f;
constexpr float StackReach = 800.0f;   // a column's survey: this far above and below the player's feet
constexpr float WaistHeight = 120.0f;  // wall traces: this far above the floor (chest height: over crates and railings)
constexpr int MaxFloors = 6;

// UWorld::SingleLineCheck(this, FCheckResult&, AActor* source, const FVector& End, const FVector& Start, DWORD flags,
// const FVector& Extent, ULightComponent*): TRUE when nothing was hit. FCheckResult: Location +0x08, Normal +0x14,
// Time +0x20 (its constructor sets the rest).
constexpr uint32_t SingleLineCheck = 0x02B6E320, FCheckResult_ctor = 0x02B7AD74;
constexpr uint32_t TraceWorld = 0x2 | 0x4 | 0x80 | 0x2000;  // movers, level (BSP), level geometry (static meshes), terrain

struct Column
{
    bool surveyed = false;
    uint8_t floors = 0;
    float z[MaxFloors] = {};
    float around = 0;        // the feet height the column was surveyed around
    uint64_t retryTick = 0;  // an empty column: survey again from this tick (level streaming)
    // Walls toward the east (+x) and north (+y) neighbours, for the floor at wallZ.
    bool wallsKnown = false, wallE = false, wallN = false;
    float wallZ = 0;
    float mapZ = NAN;  // the floor the map draws for this column (Flood), or NaN: not walkable from the player
    float mapStorey = NAN;  // the storey mapZ was found for: kept while the storey stays (the map only grows)
};

// The surveyed columns, in blocks of 32x32 cells: a pass visits every cell in reach (about 8,000 at the 3,000 range) and
// is made again whenever the player enters another cell; one std::unordered_map node per cell, scattered in memory, made
// those lookups 70% of GameTick's own time (cache misses; level 8 profile, 2026-12-14). Neighbouring cells are now
// neighbours in memory and the last block is remembered. (Game Thread)
class ColumnStore
{
public:
    static constexpr int Shift = 5, Side = 1 << Shift;
    Column& Get(int cx, int cy)
    {
        Block* b = BlockAt(cx >> Shift, cy >> Shift, true);
        return b->cells[(cy & (Side - 1)) * Side + (cx & (Side - 1))];
    }
    Column* Find(int cx, int cy)
    {
        Block* b = BlockAt(cx >> Shift, cy >> Shift, false);
        return b ? &b->cells[(cy & (Side - 1)) * Side + (cx & (Side - 1))] : nullptr;
    }
    void Clear() { blocks_.clear(), last_ = nullptr, lastKey_ = 0; }
    template <typename F> void ForEach(F&& f)
    {
        for (auto& [key, b] : blocks_)
            for (Column& c : b->cells)
                f(c);
    }

private:
    struct Block
    {
        Column cells[Side * Side];
    };
    Block* BlockAt(int bx, int by, bool create)
    {
        const int64_t key = int64_t(bx) << 32 | uint32_t(by);
        if (last_ && key == lastKey_)
            return last_;
        auto it = blocks_.find(key);
        if (it == blocks_.end())
        {
            if (!create)
                return nullptr;
            it = blocks_.emplace(key, std::make_unique<Block>()).first;
        }
        last_ = it->second.get(), lastKey_ = key;
        return last_;
    }
    std::unordered_map<int64_t, std::unique_ptr<Block>> blocks_;
    Block* last_ = nullptr;
    int64_t lastKey_ = 0;
};
ColumnStore gColumns;
uint32_t gColumnsWorld = 0;  // the world they belong to
float gStorey = NAN;                           // the storey's height the map is drawn for (GameTick), per level

float F(uint32_t a) { return std::bit_cast<float>(guest::Read32(a)); }

// Guest memory for the traces' arguments (allocated once).
struct TraceArgs
{
    uint32_t hit = 0, end = 0, start = 0, extent = 0;
};
TraceArgs& Args()
{
    static TraceArgs a = [] {
        TraceArgs t;
        const uint32_t mem = guest::SystemAlloc(0x100);
        t.hit = mem, t.end = mem + 0x60, t.start = mem + 0x70, t.extent = mem + 0x80;
        for (int i = 0; i < 3; i++)
            guest::Write32(t.extent + 4 * i, 0);
        return t;
    }();
    return a;
}

void PutVector(uint32_t a, float x, float y, float z)
{
    guest::Write32(a, std::bit_cast<uint32_t>(x));
    guest::Write32(a + 4, std::bit_cast<uint32_t>(y));
    guest::Write32(a + 8, std::bit_cast<uint32_t>(z));
}

struct Hit
{
    bool hit = false;
    float x = 0, y = 0, z = 0, nz = 0, time = 0;
};

Hit Trace(uint32_t uworld, uint32_t source, float sx, float sy, float sz, float ex, float ey, float ez)
{
    const TraceArgs& a = Args();
    guest::Call(FCheckResult_ctor, { a.hit });
    PutVector(a.start, sx, sy, sz);
    PutVector(a.end, ex, ey, ez);
    Hit h;
    h.hit = guest::Call(SingleLineCheck, { uworld, a.hit, source, a.end, a.start, TraceWorld, a.extent, 0 }) == 0;
    if (h.hit)
        h.x = F(a.hit + 8), h.y = F(a.hit + 12), h.z = F(a.hit + 16), h.nz = F(a.hit + 0x1C), h.time = F(a.hit + 0x20);
    return h;
}

// Every walkable surface in a column, top down.
void SurveyColumn(uint32_t uworld, uint32_t source, Column& c, float wx, float wy, float feet)
{
    c.floors = 0;
    c.around = feet;
    float top = feet + StackReach;
    const float bottom = feet - StackReach;
    for (int guard = 0; guard < 24 && top > bottom && c.floors < MaxFloors; guard++)
    {
        const Hit h = Trace(uworld, source, wx, wy, top, wx, wy, bottom);
        if (!h.hit)
            break;
        if (h.time <= 0.0001f)
        {
            top -= 60.0f;  // (started inside something: step down out of it)
            continue;
        }
        if (h.nz >= 0.5f)
            c.z[c.floors++] = h.z;
        top = h.z - 40.0f;  // below this surface (through its slab)
    }
    c.surveyed = true;
}

// Walkable means connected: from the player's spot, spread to the four neighbouring cells whose floor is within a step
// (StepHeight: curbs, ramps, slopes, stairs) of this one's, staying within StoreyBand of the storey's height. A cover box
// or a crate is not reached (its top is more than a step above the ground around it): an obstacle, not floor. Walls do
// not stop the spread: rooms and warehouses beside the player at the same level show up too. (Height alone had made the
// map flip between "walkable" and not whenever the player stood on a box or a hill.)
constexpr float StepHeight = 75.0f, StoreyBand = 220.0f;

const Column* ColumnAt(int cx, int cy)
{
    const Column* c = gColumns.Find(cx, cy);
    return c && c->surveyed ? c : nullptr;
}

// The floor of a column nearest `z` within `within`, or NaN.
float FloorNearest(const Column* c, float z, float within)
{
    float best = NAN;
    for (int i = 0; c && i < c->floors; i++)
        if (std::abs(c->z[i] - z) <= within && (std::isnan(best) || std::abs(c->z[i] - z) < std::abs(best - z)))
            best = c->z[i];
    return best;
}

// Whether a column holds, besides `f`, another floor within StoreyBand of the storey: the storey's own layer is there
// (f is a floor above or below it: an upper storey, a balcony, a room under the stairs). Hills and slopes are one layer:
// a column with only `f` belongs to the map at any height the spread climbs to by steps.
bool Stacked(const Column* c, float f, float storey)
{
    for (int i = 0; c && i < c->floors; i++)
        if (std::abs(c->z[i] - f) > 1.0f && std::abs(c->z[i] - storey) <= StoreyBand)
            return true;
    return false;
}

// Spread from the player's cell (sx, sy) on the floor nearest seedZ over the window of n x n cells from (cx0, cy0);
// `out` (if given) gets each reached cell's floor (NaN elsewhere). Stops after `limit` cells. Returns how many.
int Flood(int cx0, int cy0, int n, int sx, int sy, float seedZ, float band, std::vector<float>* out, int limit,
          float groundZ = NAN)
{
    if (out)
        out->assign(size_t(n) * n, NAN);
    // The seed: the player's column, else the nearest column within 3 cells with a floor near seedZ.
    int qx = sx, qy = sy;
    float qz = FloorNearest(ColumnAt(sx, sy), seedZ, 200.0f);
    if (std::isnan(qz) && !std::isnan(groundZ))  // on a hill far above or below the storey: the ground under the player
        qz = FloorNearest(ColumnAt(sx, sy), groundZ, 60.0f);
    for (int r = 1; r <= 3 && std::isnan(qz); r++)
        for (int dy = -r; dy <= r && std::isnan(qz); dy++)
            for (int dx = -r; dx <= r && std::isnan(qz); dx++)
                if (std::max(std::abs(dx), std::abs(dy)) == r)
                    if (const float z = FloorNearest(ColumnAt(sx + dx, sy + dy), seedZ, 120.0f); !std::isnan(z))
                        qx = sx + dx, qy = sy + dy, qz = z;
    if (std::isnan(qz) || qx < cx0 || qy < cy0 || qx >= cx0 + n || qy >= cy0 + n)
        return 0;
    std::vector<float> local;
    std::vector<float>& z = out ? *out : local;
    if (!out)
        z.assign(size_t(n) * n, NAN);
    std::vector<std::pair<int, int>> queue = { { qx - cx0, qy - cy0 } };
    z[size_t(qy - cy0) * n + (qx - cx0)] = qz;
    int count = 1;
    for (size_t head = 0; head < queue.size() && count < limit; head++)
    {
        const auto [gx, gy] = queue[head];
        const float here = z[size_t(gy) * n + gx];
        static const int dirs[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };
        for (const auto& d : dirs)
        {
            const int nx = gx + d[0], ny = gy + d[1];
            if (nx < 0 || ny < 0 || nx >= n || ny >= n || !std::isnan(z[size_t(ny) * n + nx]))
                continue;
            const Column* col = ColumnAt(cx0 + nx, cy0 + ny);
            const float f = FloorNearest(col, here, StepHeight);
            if (std::isnan(f) || (std::abs(f - band) > StoreyBand && Stacked(col, f, band)))
                continue;
            z[size_t(ny) * n + nx] = f;
            queue.push_back({ nx, ny });
            if (++count >= limit)
                break;
        }
    }
    return count;
}

// What the renderer draws, per cell in reach.
struct Snapshot
{
    bool valid = false;
    float x = 0, y = 0;  // the player
    float yaw = 0;       // radians: the view's direction
    // The surveyed grid around the player: n x n cells from (cx0, cy0); per cell its kind (0 nothing known, 1 the
    // player's floor, 2 a floor above, 3 a floor below) and walls (bit 0 east, bit 1 north, on the player's floor).
    int cx0 = 0, cy0 = 0, n = 0;
    std::vector<uint8_t> kinds, walls;
    std::vector<ImVec2> objectives;  // world x, y
    uint64_t version = 0;  // changes whenever the grid does
};

std::mutex gMutex;
Snapshot gSnap;  // (gMutex)

// The offsets of stObjectiveInfo's target and offset (from the struct's properties), found once.
struct ObjectiveLayout
{
    bool found = false;
    uint32_t size = 0, target = 0, offset = 0;
};

ObjectiveLayout FindObjectiveLayout(uint32_t canvasObject)
{
    ObjectiveLayout l;
    const uint32_t arrayProp = ue3::FindPropertyField(canvasObject, "m_aryObjectSymbol");
    const uint32_t inner = arrayProp ? guest::Read32(arrayProp + 0x70) : 0;  // the StructProperty
    const uint32_t st = inner ? guest::Read32(inner + 0x70) : 0;             // the ScriptStruct
    if (!st)
        return l;
    l.size = guest::Read32(inner + 0x4C);
    bool target = false, offset = false;
    for (uint32_t q = guest::Read32(st + 0x4C); q; q = guest::Read32(q + 0x40))
    {
        std::string n = ue3::PathName(q);
        n = n.substr(n.find_last_of(".:") + 1);
        if (n == "m_targetObject")
            l.target = guest::Read32(q + 0x5C), target = true;
        else if (n == "m_offset")
            l.offset = guest::Read32(q + 0x5C), offset = true;
    }
    l.found = target && offset && l.size;
    return l;
}

std::vector<ImVec2> ReadObjectives(uint32_t pc)
{
    std::vector<ImVec2> out;
    const uint32_t hud = ue3::GetObject(pc, "myHUD").value_or(0);
    const uint32_t movie = hud ? ue3::GetObject(hud, "m_HudMovie").value_or(0) : 0;
    const uint32_t canvas = movie ? ue3::GetObject(movie, "m_hudCanvas").value_or(0) : 0;
    const auto slots = canvas ? ue3::FindProperty(canvas, "m_canvasObject") : std::nullopt;
    if (!slots)
        return out;
    static ObjectiveLayout layout;
    for (uint32_t k = 0; k < 16; k++)
    {
        const uint32_t o = guest::Read32(slots->address + k * 4);
        if (!o || o < 0x10000000 || o >= 0x50000000 || ue3::ClassName(o) != "DevilsThirdGfxMovieHudCanvasObject_Objective")
            continue;
        if (!layout.found)
            layout = FindObjectiveLayout(o);
        const auto ary = ue3::FindProperty(o, "m_aryObjectSymbol");
        if (!layout.found || !ary)
            break;
        const uint32_t data = guest::Read32(ary->address), count = guest::Read32(ary->address + 4);
        for (uint32_t i = 0; i < count && i < 32; i++)
        {
            const uint32_t e = data + i * layout.size;
            const uint32_t target = guest::Read32(e + layout.target);
            const auto loc = target ? ue3::FindProperty(target, "Location") : std::nullopt;
            if (loc)
                out.push_back({ F(loc->address) + F(e + layout.offset), F(loc->address + 4) + F(e + layout.offset + 4) });
        }
        break;
    }
    return out;
}

float Range() { return std::clamp(settings::GetFloat("gameplay.minimap_range", 3000.0f), 1000.0f, 10000.0f); }
} // namespace

bool Enabled() { return settings::Get("gameplay.minimap", "off") == "on"; }

void Toggle()
{
    const bool on = !Enabled();
    settings::Set("gameplay.minimap", on ? "on" : "off");
    settings::Save();
    dtlog::Important("[minimap] %s\n", on ? "on" : "off");
}

void GameTick(uint32_t engine)
{
    static uint64_t ticks = 0;
    ticks++;
    if (!Enabled() || game_ui::Current() != game_ui::State::Gameplay)
    {
        std::lock_guard lock(gMutex);
        gSnap.valid = false;
        return;
    }
    const uint32_t world = ue3::Call(engine, "GetCurrentWorldInfo").value_or(0);
    const uint32_t pc = world ? ue3::Call(world, "GetALocalPlayerController").value_or(0) : 0;
    const uint32_t pawn = pc ? ue3::GetObject(pc, "Pawn").value_or(0) : 0;
    const auto loc = pawn ? ue3::FindProperty(pawn, "Location") : std::nullopt;
    const auto rot = pc ? ue3::FindProperty(pc, "Rotation") : std::nullopt;
    const uint32_t uworld = world ? ue3::OuterOf(ue3::OuterOf(world)) : 0;
    if (!loc || !rot || !uworld)
    {
        std::lock_guard lock(gMutex);
        gSnap.valid = false;
        return;
    }
    if (world != gColumnsWorld)  // a new level: start a new survey
    {
        gColumns.Clear();
        gColumnsWorld = world;
        gStorey = NAN;
    }
    const float px = F(loc->address), py = F(loc->address + 4), pz = F(loc->address + 8);
    // The storey the map is drawn for (its height): the ground under the player, changed only when the player has been
    // for a second on a large connected area over StoreyBand away (stairs to another storey), not on a box, a crate or
    // cover (a small area), and not by curbs, slopes or jumps.
    float& storey = gStorey;
    static int differs = 0;
    // (The ground is looked for far below: in a helicopter or on a vehicle ride the player is high above it, and a
    // storey started at the player's own height had left every surveyed column empty: nothing up there.)
    float under = NAN;
    if (const Hit h = Trace(uworld, pawn, px, py, pz, px, py, pz - 100000.0f); h.hit)
        under = h.z;
    // No ground below at all for a second (a flight above the clouds, as at level 8's start: nothing there has
    // collision): the map hides instead of showing an empty panel.
    static int noGround = 0;
    noGround = std::isnan(under) ? noGround + 1 : 0;
    if (noGround >= 50 || (std::isnan(storey) && std::isnan(under)))
    {
        static const bool logMap = getenv("DT_LOG_MINIMAP") != nullptr;
        static uint64_t lastLog = 0;
        if (logMap && ticks >= lastLog + 50)
            lastLog = ticks, dtlog::Important("[minimap] player %.0f,%.0f,%.0f: no ground below (hidden)\n", px, py, pz);
        std::lock_guard lock(gMutex);
        gSnap.valid = false;
        return;
    }
    if (std::isnan(storey))
        storey = under;
    // The survey follows the ground under the player (hills rise and fall further than one survey reaches); columns are
    // surveyed again only when it has moved by half a survey's reach.
    const float feet = std::isnan(under) ? storey : under;

    // Survey, nearest first, within about 0.6 ms a tick. A pass that found nothing to do is not repeated until the player
    // moves to another cell or floor (or a second has passed: empty columns retried, level streaming).
    const int pcx = int(std::floor(px / CellSize)), pcy = int(std::floor(py / CellSize));
    const int reach = int(std::ceil(Range() * 1.42f / CellSize)) + 1;  // (the square's corners, turned)
    static int doneCx = INT32_MIN, doneCy = INT32_MIN, doneReach = 0;
    static float doneFeet = 0;
    static uint64_t doneTick = 0;
    static bool changed = true;  // the survey changed since the cells were last handed to the renderer
    const bool settled = pcx == doneCx && pcy == doneCy && reach == doneReach && std::abs(feet - doneFeet) < 20.0f &&
                         ticks < doneTick + 50;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(600);
    bool outOfTime = settled, worked = false;
    int visited = 0;
    for (int ring = 0; ring <= reach && !outOfTime; ring++)
        for (int dy = -ring; dy <= ring && !outOfTime; dy++)
            for (int dx = -ring; dx <= ring && !outOfTime; dx++)
            {
                if (std::max(std::abs(dx), std::abs(dy)) != ring)
                    continue;
                Column& c = gColumns.Get(pcx + dx, pcy + dy);
                const float wx = (float(pcx + dx) + 0.5f) * CellSize, wy = (float(pcy + dy) + 0.5f) * CellSize;
                const bool stale = !c.surveyed || std::abs(c.around - feet) > StackReach * 0.5f ||
                                   (c.floors == 0 && ticks >= c.retryTick && c.retryTick);
                if (stale)
                {
                    worked = true;
                    SurveyColumn(uworld, pawn, c, wx, wy, feet);
                    c.wallsKnown = false;
                    c.retryTick = c.floors == 0 ? ticks + 300 : 0;
                }
                const float floorZ = c.mapZ;  // walls where the map draws floor, at that floor's height
                if (!std::isnan(floorZ) && (!c.wallsKnown || std::abs(c.wallZ - floorZ) > 1.0f))
                {
                    worked = true;
                    const float z = floorZ + WaistHeight;
                    c.wallE = Trace(uworld, pawn, wx, wy, z, wx + CellSize, wy, z).hit;
                    c.wallN = Trace(uworld, pawn, wx, wy, z, wx, wy + CellSize, z).hit;
                    c.wallsKnown = true, c.wallZ = floorZ;
                }
                // (the clock every 32 cells, or after a trace: most cells need nothing)
                if ((++visited & 31) == 0 || stale)
                    outOfTime = std::chrono::steady_clock::now() > deadline;
            }
    // Another storey? Only a large connected area counts (a box's top is a few cells).
    // (Only over or under the storey's own floor: walking up a hill or down a slope is the same layer. In level 8's
    // hills the storey had changed every few seconds, and the map started over each time.)
    if (!std::isnan(under) && std::abs(under - storey) > StoreyBand && Stacked(ColumnAt(pcx, pcy), under, storey))
    {
        const int area = Flood(pcx - 12, pcy - 12, 25, pcx, pcy, under, under, nullptr, 40);
        if (area >= 40 && ++differs >= 50)
        {
            storey = under, differs = 0, changed = true;
            doneCx = INT32_MIN;
            dtlog::Important("[minimap] storey at %.0f\n", storey);
        }
        else if (area < 40)
            differs = 0;
    }
    else
        differs = 0;
    if (!settled)
    {
        changed |= worked || pcx != doneCx || pcy != doneCy || std::abs(feet - doneFeet) >= 20.0f;
        if (!outOfTime && !worked)  // a complete pass with nothing to do
            doneCx = pcx, doneCy = pcy, doneReach = reach, doneFeet = feet, doneTick = ticks;
        else
            doneCx = INT32_MIN;
    }

    if (ticks % 2)
        return;  // the picture: 25+ times a second is plenty
    Snapshot s;
    s.valid = true;
    s.x = px, s.y = py;
    s.yaw = float(int32_t(guest::Read32(rot->address + 4)) & 0xFFFF) * (6.2831853f / 65536.0f);
    s.objectives = ReadObjectives(pc);
    if (!changed)
    {
        // The cells are as last handed over: only the player and the objectives move.
        std::lock_guard lock(gMutex);
        gSnap.valid = true, gSnap.x = s.x, gSnap.y = s.y, gSnap.yaw = s.yaw, gSnap.objectives = std::move(s.objectives);
        return;
    }
    changed = false;
    static uint64_t versions = 0;
    s.version = ++versions;
    s.n = 2 * reach + 1, s.cx0 = pcx - reach, s.cy0 = pcy - reach;
    s.kinds.assign(size_t(s.n) * s.n, 0);
    s.walls.assign(size_t(s.n) * s.n, 0);
    std::vector<float> reached;
    const int floodCount = Flood(s.cx0, s.cy0, s.n, pcx, pcy, storey, storey, &reached, s.n * s.n, under);
    // DT_LOG_MINIMAP (testing): the storey, the ground under the player, the player's column and the flood.
    static const bool logMap = getenv("DT_LOG_MINIMAP") != nullptr;
    static uint64_t lastLog = 0;
    if (logMap && ticks >= lastLog + 50)
    {
        lastLog = ticks;
        std::string floors;
        if (const Column* c = ColumnAt(pcx, pcy))
            for (int i = 0; i < c->floors; i++)
                floors += " " + std::to_string(int(c->z[i]));
        else
            floors = " (not surveyed)";
        size_t surveyed = 0, empty = 0;
        gColumns.ForEach([&](const Column& c) { surveyed += c.surveyed, empty += c.surveyed && !c.floors; });
        dtlog::Important("[minimap] player %.0f,%.0f,%.0f under %.0f storey %.0f; column floors:%s; flood %d cells; %zu columns "
                         "surveyed (%zu empty)\n", px, py, pz, under, storey, floors.c_str(), floodCount, surveyed, empty);
    }
    for (int gy = 0; gy < s.n; gy++)
        for (int gx = 0; gx < s.n; gx++)
        {
            Column* found = gColumns.Find(s.cx0 + gx, s.cy0 + gy);
            if (!found)
                continue;
            Column& c = *found;
            const size_t i = size_t(gy) * s.n + gx;
            // Floor reached once on this storey stays on the map: the flood starts from the player, so ground behind a
            // drop or a gap bigger than a step (left after jumping down) had vanished at once, and new ground appeared,
            // as the player crossed it. Kept while the column still has that floor; a new storey starts afresh.
            float z = reached[i];
            if (std::isnan(z) && c.mapStorey == storey && !std::isnan(FloorNearest(&c, c.mapZ, 1.0f)))
                z = c.mapZ;
            if (!(c.mapZ == z) && !(std::isnan(c.mapZ) && std::isnan(z)))
                doneCx = INT32_MIN;  // (new floors to trace walls for: survey again next tick)
            c.mapZ = z;
            c.mapStorey = std::isnan(z) ? NAN : storey;
            if (std::isnan(c.mapZ))
                continue;
            s.kinds[i] = 1;
            if (c.wallsKnown && std::abs(c.wallZ - c.mapZ) <= 1.0f)
                s.walls[i] = uint8_t((c.wallE ? 1 : 0) | (c.wallN ? 2 : 0));
        }
    std::lock_guard lock(gMutex);
    gSnap = std::move(s);
}

namespace
{
// Liang-Barsky: the segment p-q clipped to the box lo-hi; false when nothing is left.
bool ClipSegment(ImVec2& p, ImVec2& q, ImVec2 lo, ImVec2 hi)
{
    float t0 = 0, t1 = 1;
    const float dx = q.x - p.x, dy = q.y - p.y;
    const float ps[4] = { -dx, dx, -dy, dy }, qs[4] = { p.x - lo.x, hi.x - p.x, p.y - lo.y, hi.y - p.y };
    for (int i = 0; i < 4; i++)
    {
        if (ps[i] == 0)
        {
            if (qs[i] < 0)
                return false;
            continue;
        }
        const float t = qs[i] / ps[i];
        if (ps[i] < 0)
            t0 = std::max(t0, t);
        else
            t1 = std::min(t1, t);
    }
    if (t0 > t1)
        return false;
    const ImVec2 a{ p.x + dx * t0, p.y + dy * t0 }, b{ p.x + dx * t1, p.y + dy * t1 };
    p = a, q = b;
    return true;
}
} // namespace

namespace
{
// Outlines in grid coordinates (cell-centre units: corner (gx, gy) is the centre of cell gx, gy): marching squares over a
// mask, the pieces chained into lines, each straightened (Douglas-Peucker), the short cuts marching squares makes at a
// corner replaced by the corner itself, and tiny closed loops (posts, barrels) dropped. Architectural lines: straight
// runs and sharp corners, not the rounded shapes the cut corners give.
using Line = std::vector<ImVec2>;

void Simplify(const Line& in, size_t a, size_t b, float tol, std::vector<bool>& keep)
{
    if (b <= a + 1)
        return;
    const ImVec2 p = in[a], q = in[b];
    const float dx = q.x - p.x, dy = q.y - p.y, len = std::sqrt(dx * dx + dy * dy);
    float worst = -1;
    size_t at = a;
    for (size_t i = a + 1; i < b; i++)
    {
        const float d = len > 1e-4f ? std::abs(dy * (in[i].x - p.x) - dx * (in[i].y - p.y)) / len
                                    : std::hypot(in[i].x - p.x, in[i].y - p.y);
        if (d > worst)
            worst = d, at = i;
    }
    if (worst > tol)
    {
        keep[at] = true;
        Simplify(in, a, at, tol, keep);
        Simplify(in, at, b, tol, keep);
    }
}

float Len(ImVec2 a, ImVec2 b) { return std::hypot(b.x - a.x, b.y - a.y); }

// Where the lines a1-a2 and b1-b2 cross (false when parallel).
bool Cross(ImVec2 a1, ImVec2 a2, ImVec2 b1, ImVec2 b2, ImVec2& out)
{
    const float d1x = a2.x - a1.x, d1y = a2.y - a1.y, d2x = b2.x - b1.x, d2y = b2.y - b1.y;
    const float den = d1x * d2y - d1y * d2x;
    if (std::abs(den) < 1e-4f)
        return false;
    const float t = ((b1.x - a1.x) * d2y - (b1.y - a1.y) * d2x) / den;
    out = { a1.x + d1x * t, a1.y + d1y * t };
    return true;
}

void Outlines(const std::vector<uint8_t>& kinds, int n, bool (*in)(uint8_t), std::vector<Line>& out)
{
    auto at = [&](int gx, int gy) { return gx >= 0 && gy >= 0 && gx < n && gy < n && in(kinds[size_t(gy) * n + gx]); };
    // The pieces: in doubled coordinates (cell edge midpoints are at odd values), so ends match exactly.
    std::vector<std::pair<int64_t, int64_t>> segs;
    auto key = [](int x2, int y2) { return int64_t(x2) << 32 | uint32_t(y2); };
    for (int gy = -1; gy < n; gy++)
        for (int gx = -1; gx < n; gx++)
        {
            const int cx[4] = { gx, gx + 1, gx + 1, gx }, cy[4] = { gy, gy, gy + 1, gy + 1 };
            bool v[4];
            int count = 0;
            for (int i = 0; i < 4; i++)
                count += v[i] = at(cx[i], cy[i]);
            if (count == 0 || count == 4)
                continue;
            auto mid = [&](int i) {
                const int j = (i + 1) % 4;
                return key(cx[i] + cx[j], cy[i] + cy[j]);
            };
            if (count == 2 && v[0] == v[2])  // a saddle: a piece around each set corner
            {
                for (int i = 0; i < 4; i++)
                    if (v[i])
                        segs.push_back({ mid((i + 3) % 4), mid(i) });
                continue;
            }
            int64_t cut[2];
            int nc = 0;
            for (int i = 0; i < 4 && nc < 2; i++)
                if (v[i] != v[(i + 1) % 4])
                    cut[nc++] = mid(i);
            if (nc == 2)
                segs.push_back({ cut[0], cut[1] });
        }
    // Chain them.
    std::unordered_map<int64_t, std::vector<size_t>> ends;
    for (size_t i = 0; i < segs.size(); i++)
        ends[segs[i].first].push_back(i), ends[segs[i].second].push_back(i);
    std::vector<bool> used(segs.size());
    auto point = [](int64_t k) { return ImVec2{ float(int32_t(k >> 32)) * 0.5f, float(int32_t(uint32_t(k))) * 0.5f }; };
    for (size_t first = 0; first < segs.size(); first++)
    {
        if (used[first])
            continue;
        used[first] = true;
        std::vector<int64_t> chain = { segs[first].first, segs[first].second };
        for (int dir = 0; dir < 2; dir++)  // grow at the back, then (reversed) at the front
        {
            for (;;)
            {
                const int64_t tail = chain.back();
                size_t next = SIZE_MAX;
                for (size_t sIdx : ends[tail])
                    if (!used[sIdx])
                    {
                        next = sIdx;
                        break;
                    }
                if (next == SIZE_MAX)
                    break;
                used[next] = true;
                chain.push_back(segs[next].first == tail ? segs[next].second : segs[next].first);
            }
            std::reverse(chain.begin(), chain.end());
        }
        Line line;
        for (int64_t k : chain)
            line.push_back(point(k));
        const bool closed = chain.size() > 2 && chain.front() == chain.back();
        float length = 0;
        for (size_t i = 0; i + 1 < line.size(); i++)
            length += Len(line[i], line[i + 1]);
        if (closed && length < 6.0f)
            continue;  // a post or a barrel
        if (!closed && length < 3.0f)
            continue;  // (bits of stairs and railings)
        // Straighten.
        std::vector<bool> keep(line.size());
        keep.front() = keep.back() = true;
        Simplify(line, 0, line.size() - 1, 0.75f, keep);
        Line simple;
        for (size_t i = 0; i < line.size(); i++)
            if (keep[i])
                simple.push_back(line[i]);
        // Sharp corners: a short piece between two longer ones becomes their crossing.
        Line sharp;
        for (size_t i = 0; i < simple.size(); i++)
        {
            if (i >= 1 && i + 2 < simple.size() && Len(simple[i], simple[i + 1]) <= 1.25f &&
                Len(simple[i - 1], simple[i]) >= 1.2f && Len(simple[i + 1], simple[i + 2]) >= 1.2f)
            {
                ImVec2 x;
                const ImVec2 m{ (simple[i].x + simple[i + 1].x) / 2, (simple[i].y + simple[i + 1].y) / 2 };
                if (Cross(simple[i - 1], simple[i], simple[i + 1], simple[i + 2], x) && Len(x, m) < 1.5f)
                {
                    sharp.push_back(x);
                    i++;  // (the short piece's end is replaced too)
                    continue;
                }
            }
            sharp.push_back(simple[i]);
        }
        out.push_back(std::move(sharp));
    }
}

struct OutlineCache
{
    uint64_t version = ~0ull;
    std::vector<Line> mine;
};
} // namespace

void Draw()
{
    if (!Enabled() || game_ui::Current() != game_ui::State::Gameplay || game_ui::CutsceneOrMovie())
        return;
    Snapshot s;
    {
        std::lock_guard lock(gMutex);
        if (!gSnap.valid)
            return;
        s = gSnap;
    }
    // In the game picture's 1280x720 units (letterboxed like the game), top right, clear of the HUD: a rectangle.
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float scale = std::min(vp->Size.x / 1280.0f, vp->Size.y / 720.0f);
    const float ox = vp->Pos.x + (vp->Size.x - 1280 * scale) / 2, oy = vp->Pos.y + (vp->Size.y - 720 * scale) / 2;
    const float halfW = 100.0f * scale, halfH = 62.0f * scale;
    const ImVec2 c{ ox + (1280 - 36 - 100) * scale, oy + (36 + 62) * scale };
    const float k = halfW / Range();  // the range reaches the left and right edges
    // gameplay.minimap_rotation: "camera" turns the map with the view (forward up), "north" keeps it fixed. The turn is
    // smoothed (the camera's yaw jumps with every mouse movement).
    const bool northUp = settings::Get("gameplay.minimap_rotation", "camera") == "north";
    static float shownYaw = 0;
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    const float dt = std::min(0.1f, std::chrono::duration<float>(now - last).count());
    last = now;
    float diff = std::remainder(s.yaw - shownYaw, 6.2831853f);
    shownYaw += diff * std::min(1.0f, dt * 14.0f);
    const float viewYaw = northUp ? -1.5707963f : shownYaw;  // north up: world +x (yaw 0) points right... see below
    // UE3: x forward at yaw 0, y right, yaw clockwise from above. The map's up is the direction viewYaw.
    const float fx = std::cos(viewYaw), fy = std::sin(viewYaw);
    auto toScreen = [&](float wx, float wy) {
        const float dx = wx - s.x, dy = wy - s.y;
        const float right = -dx * fy + dy * fx, forward = dx * fx + dy * fy;
        return ImVec2{ c.x + right * k, c.y - forward * k };
    };

    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    const ImVec2 lo{ c.x - halfW, c.y - halfH }, hi{ c.x + halfW, c.y + halfH };
    // The style of the game's mission briefings (Delta Briefing Systems): muted grey-teal on dark translucent panels,
    // thin light lines, a blueprint grid with ruler ticks and small labels along the edges, "+" marks at the corners, a
    // header tab with a notched corner. White for markers.
    const ImU32 cyan = IM_COL32(186, 214, 214, 235);  // (the lines' colour)
    const float cut = 9.0f * scale;
    const ImVec2 panel[5] = { { lo.x + cut, lo.y }, { hi.x, lo.y }, hi, { lo.x, hi.y }, { lo.x, lo.y + cut } };
    dl->AddConvexPolyFilled(panel, 5, IM_COL32(24, 36, 38, 200));

    // A faint grid every 500 units, turning with the map.
    const float range = Range() * 1.6f;
    auto clipLine = [&](ImVec2 p, ImVec2 q, ImU32 col, float width) {
        if (ClipSegment(p, q, lo, hi))
            dl->AddLine(p, q, col, width);
    };
    {
        constexpr float Step = 500.0f;
        const ImU32 gridCol = IM_COL32(186, 214, 214, 26);
        for (float gx = std::floor((s.x - range) / Step) * Step; gx <= s.x + range; gx += Step)
            clipLine(toScreen(gx, s.y - range), toScreen(gx, s.y + range), gridCol, 1.0f);
        for (float gy = std::floor((s.y - range) / Step) * Step; gy <= s.y + range; gy += Step)
            clipLine(toScreen(s.x - range, gy), toScreen(s.x + range, gy), gridCol, 1.0f);
    }
    // Where the player can stand: a dark teal tint with a fine cyan hatch, from an image of the surveyed grid (a few
    // texels a cell, the walkable mask blended between cell centres so its edges are smooth), turned with the map and
    // clipped to the panel. Made again only when the survey changes.
    {
        constexpr int TexSize = 512;
        static ImTextureData* tex = nullptr;
        static uint64_t texVersion = ~0ull;
        if (!tex)
        {
            tex = IM_NEW(ImTextureData)();
            tex->Create(ImTextureFormat_RGBA32, TexSize, TexSize);
            memset(tex->GetPixels(), 0, size_t(TexSize) * TexSize * 4);
            ImGui::RegisterUserTexture(tex);
        }
        const int per = std::clamp(TexSize / std::max(1, s.n), 1, 8);  // texels a cell
        if (texVersion != s.version)
        {
            texVersion = s.version;
            uint8_t* px = static_cast<uint8_t*>(tex->GetPixels());
            memset(px, 0, size_t(TexSize) * TexSize * 4);
            auto walk = [&](int gx, int gy) {
                return gx >= 0 && gy >= 0 && gx < s.n && gy < s.n && s.kinds[size_t(gy) * s.n + gx] == 1 ? 1.0f : 0.0f;
            };
            const int size = std::min(TexSize, s.n * per), period = std::max(3, per * 2), stripe = std::max(1, per / 3);
            for (int ty = 0; ty < size; ty++)
                for (int tx = 0; tx < size; tx++)
                {
                    // Bilinear between the four nearest cell centres, then a narrow threshold: a smooth edge.
                    const float u = (float(tx) + 0.5f) / float(per) - 0.5f, v = (float(ty) + 0.5f) / float(per) - 0.5f;
                    const int i0 = int(std::floor(u)), j0 = int(std::floor(v));
                    const float fu = u - float(i0), fv = v - float(j0);
                    const float m = walk(i0, j0) * (1 - fu) * (1 - fv) + walk(i0 + 1, j0) * fu * (1 - fv) +
                                    walk(i0, j0 + 1) * (1 - fu) * fv + walk(i0 + 1, j0 + 1) * fu * fv;
                    const float a = std::clamp((m - 0.35f) / 0.3f, 0.0f, 1.0f);
                    if (a <= 0)
                        continue;
                    const bool hatch = (tx + ty) % period < stripe;
                    uint8_t* p = px + (size_t(ty) * TexSize + tx) * 4;
                    p[0] = hatch ? 186 : 78, p[1] = hatch ? 214 : 108, p[2] = hatch ? 214 : 110;
                    p[3] = uint8_t(float(hatch ? 52 : 80) * a);
                }
            if (tex->Status == ImTextureStatus_OK)
            {
                const ImTextureRect r{ 0, 0, uint16_t(TexSize), uint16_t(TexSize) };
                tex->Updates.clear();
                tex->Updates.push_back(r);
                tex->UpdateRect = r;
                tex->SetStatus(ImTextureStatus_WantUpdates);
            }
        }
        const float x0 = float(s.cx0) * CellSize, y0 = float(s.cy0) * CellSize, x1 = x0 + float(s.n) * CellSize,
                    y1 = y0 + float(s.n) * CellSize;
        const float uv = float(s.n * per) / float(TexSize);
        dl->PushClipRect(lo, hi, true);
        dl->AddImageQuad(tex->GetTexRef(), toScreen(x0, y0), toScreen(x1, y0), toScreen(x1, y1), toScreen(x0, y1),
            ImVec2(0, 0), ImVec2(uv, 0), ImVec2(uv, uv), ImVec2(0, uv));
        dl->PopClipRect();
    }
    // The outlines: the walkable area's edges in the HUD's cyan, with a soft glow (made again only when the survey
    // changes).
    static OutlineCache cache;
    if (cache.version != s.version)
    {
        cache.version = s.version;
        cache.mine.clear();
        Outlines(s.kinds, s.n, [](uint8_t k) { return k == 1; }, cache.mine);
    }
    auto gridToScreen = [&](ImVec2 g) {
        return toScreen((float(s.cx0) + g.x + 0.5f) * CellSize, (float(s.cy0) + g.y + 0.5f) * CellSize);
    };
    auto wall = [&](ImVec2 p, ImVec2 q) {
        if (!ClipSegment(p, q, lo, hi))
            return;
        dl->AddLine(p, q, IM_COL32(186, 214, 214, 30), 4.0f * scale);  // a soft glow
        dl->AddLine(p, q, cyan, 1.3f * scale);
    };
    for (const Line& l : cache.mine)
        for (size_t i = 0; i + 1 < l.size(); i++)
            wall(gridToScreen(l[i]), gridToScreen(l[i + 1]));
    // Walls inside the player's floor (both sides walkable, a wall between them): a blocked edge that joins another (a
    // lone edge is a post, a barrel or a railing).
    auto kindAt = [&](int gx, int gy) -> uint8_t {
        return gx < 0 || gy < 0 || gx >= s.n || gy >= s.n ? 0 : s.kinds[size_t(gy) * s.n + gx];
    };
    auto wallAt = [&](int gx, int gy) -> uint8_t {
        return gx < 0 || gy < 0 || gx >= s.n || gy >= s.n ? 0 : s.walls[size_t(gy) * s.n + gx];
    };
    auto has = [&](int gx, int gy, int dir) { return (wallAt(gx, gy) >> dir) & 1; };
    for (int gy = 0; gy < s.n; gy++)
        for (int gx = 0; gx < s.n; gx++)
        {
            if (kindAt(gx, gy) != 1)
                continue;
            const float x0 = float(s.cx0 + gx) * CellSize, y0 = float(s.cy0 + gy) * CellSize;
            const float x1 = x0 + CellSize, y1 = y0 + CellSize;
            if (has(gx, gy, 0) && kindAt(gx + 1, gy) == 1 &&
                (has(gx, gy - 1, 0) || has(gx, gy + 1, 0) || has(gx, gy, 1) || has(gx + 1, gy, 1) || has(gx, gy - 1, 1) ||
                    has(gx + 1, gy - 1, 1)))
                wall(toScreen(x1, y0), toScreen(x1, y1));
            if (has(gx, gy, 1) && kindAt(gx, gy + 1) == 1 &&
                (has(gx - 1, gy, 1) || has(gx + 1, gy, 1) || has(gx, gy, 0) || has(gx - 1, gy, 0) || has(gx, gy + 1, 0) ||
                    has(gx - 1, gy + 1, 0)))
                wall(toScreen(x0, y1), toScreen(x1, y1));
        }
    // The frame: a thin outline, ruler ticks with small labels along the top and left edges, "+" marks at the corners,
    // and a header tab above (the briefings' tabs: a notched corner with a "+", a spaced caption).
    const ImU32 frameCol = IM_COL32(186, 214, 214, 150), faint = IM_COL32(186, 214, 214, 95);
    for (int i = 0; i < 5; i++)
        dl->AddLine(panel[i], panel[(i + 1) % 5], frameCol, 1.0f * scale);
    ImFont* font = static_cast<ImFont*>(gpu::overlay::MenuFonts().value);
    {
        const float tick = 3.0f * scale, small = 7.0f * scale;
        for (int i = 1; i < 8; i++)  // along the top: 1..7
        {
            const float x = lo.x + (hi.x - lo.x) * float(i) / 8.0f;
            dl->AddLine({ x, lo.y }, { x, lo.y + tick }, faint, 1.0f);
            if (font)
            {
                const char label[2] = { char('0' + i), 0 };
                dl->AddText(font, small, { x + 1.5f * scale, lo.y + 1.0f * scale }, faint, label);
            }
        }
        for (int i = 1; i < 5; i++)  // down the left: A..D
        {
            const float y = lo.y + (hi.y - lo.y) * float(i) / 5.0f;
            dl->AddLine({ lo.x, y }, { lo.x + tick, y }, faint, 1.0f);
            if (font)
            {
                const char label[2] = { char('A' + i - 1), 0 };
                dl->AddText(font, small, { lo.x + 2.0f * scale, y + 1.0f * scale }, faint, label);
            }
        }
        const float arm = 3.5f * scale, gap = 4.0f * scale;  // "+" just outside each corner
        for (const ImVec2 p : { ImVec2{ lo.x - gap, lo.y - gap }, ImVec2{ hi.x + gap, lo.y - gap }, ImVec2{ hi.x + gap, hi.y + gap },
                 ImVec2{ lo.x - gap, hi.y + gap } })
        {
            dl->AddLine({ p.x - arm, p.y }, { p.x + arm, p.y }, frameCol, 1.0f * scale);
            dl->AddLine({ p.x, p.y - arm }, { p.x, p.y + arm }, frameCol, 1.0f * scale);
        }
        // The header tab: above the panel's left part.
        const float h = 12.0f * scale, w = 92.0f * scale, y1 = lo.y - 3.0f * scale, y0 = y1 - h, notch = 5.0f * scale;
        const ImVec2 tab[5] = { { lo.x + notch, y0 }, { lo.x + w, y0 }, { lo.x + w, y1 }, { lo.x, y1 }, { lo.x, y0 + notch } };
        dl->AddConvexPolyFilled(tab, 5, IM_COL32(24, 36, 38, 215));
        for (int i = 0; i < 5; i++)
            dl->AddLine(tab[i], tab[(i + 1) % 5], frameCol, 1.0f * scale);
        dl->AddLine({ lo.x + 4.0f * scale, y0 + h / 2 }, { lo.x + 9.0f * scale, y0 + h / 2 }, cyan, 1.0f * scale);  // "+"
        dl->AddLine({ lo.x + 6.5f * scale, y0 + h / 2 - 2.5f * scale }, { lo.x + 6.5f * scale, y0 + h / 2 + 2.5f * scale }, cyan,
            1.0f * scale);
        if (font)
        {
            const float size = 8.5f * scale;
            float x = lo.x + 14.0f * scale;
            for (const char* ch = "TACTICAL MAP"; *ch; ch++)  // spaced capitals, as the briefings' captions
            {
                const char one[2] = { *ch, 0 };
                dl->AddText(font, size, { x, y0 + (h - size) / 2 }, cyan, one);
                x += font->CalcTextSizeA(size, FLT_MAX, 0, one).x + 1.2f * scale;
            }
        }
    }
    // Objectives: white rings round a dot, as the game marks its targets; on the edge (pointing their way) when beyond
    // the map.
    for (const ImVec2& o : s.objectives)
    {
        const ImVec2 p = toScreen(o.x, o.y);
        const float dx = p.x - c.x, dy = p.y - c.y, dist = std::sqrt(dx * dx + dy * dy);
        const ImU32 white = IM_COL32(255, 255, 255, 245), shade = IM_COL32(0, 0, 0, 170);
        const float edge = std::max(std::abs(dx) / halfW, std::abs(dy) / halfH);  // 1 on the rectangle's edge
        if (edge > 1.0f - 6.0f * scale / halfH && dist > 0)
        {
            const float ux = dx / dist, uy = dy / dist;
            const float toEdge = dist / edge;  // the distance to the edge along this direction
            const ImVec2 tip{ c.x + ux * (toEdge + 1.0f * scale), c.y + uy * (toEdge + 1.0f * scale) };
            const ImVec2 base{ c.x + ux * (toEdge - 10.0f * scale), c.y + uy * (toEdge - 10.0f * scale) };
            const ImVec2 side{ -uy * 6.0f * scale, ux * 6.0f * scale };
            const ImVec2 b1{ base.x + side.x, base.y + side.y }, b2{ base.x - side.x, base.y - side.y };
            dl->AddTriangleFilled(tip, b1, b2, white);
            dl->AddLine(tip, b1, shade, 1.0f * scale), dl->AddLine(b1, b2, shade, 1.0f * scale), dl->AddLine(b2, tip, shade, 1.0f * scale);
        }
        else
        {
            dl->AddCircle(p, 6.5f * scale, shade, 24, 3.0f * scale);
            dl->AddCircle(p, 6.5f * scale, white, 24, 1.5f * scale);
            dl->AddCircleFilled(p, 2.8f * scale, shade, 12);
            dl->AddCircleFilled(p, 2.2f * scale, white, 12);
        }
    }
    // The player: an arrow in the view's direction (up when the map turns with the camera).
    const float a = 9.0f * scale;
    const float arrowYaw = northUp ? shownYaw - viewYaw : 0.0f;  // clockwise from up
    const float ca = std::cos(arrowYaw), sa = std::sin(arrowYaw);
    auto turn = [&](float x, float y) { return ImVec2{ c.x + x * ca - y * sa, c.y + x * sa + y * ca }; };
    const ImVec2 tip = turn(0, -a), l = turn(-a * 0.65f, a * 0.7f), r = turn(a * 0.65f, a * 0.7f), m = turn(0, a * 0.3f);
    dl->AddTriangleFilled(tip, r, m, IM_COL32(255, 255, 255, 240));
    dl->AddTriangleFilled(tip, m, l, IM_COL32(255, 255, 255, 240));
    const ImVec2 arrow[] = { tip, r, m, l };
    for (int i = 0; i < 4; i++)
        dl->AddLine(arrow[i], arrow[(i + 1) % 4], IM_COL32(0, 0, 0, 200), 1.2f * scale);
}
} // namespace host::minimap
