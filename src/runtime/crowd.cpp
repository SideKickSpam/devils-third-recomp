// The engine's crowd agents (AGameCrowdAgent, UE3's GameFramework crowds) at high frame rates.
//
// Each agent works out where to go every tick (AGameCrowdAgent::UpdatePendingVelocity): avoidance and obstacle checks
// along the navigation mesh (UNavigationHandle::ObstacleLineCheck). The game was made for a 50 Hz tick; uncapped, an
// indoor fight in level 8 (section s_10asl_r350) spent a third of the Game Thread there (profile, 2026-12-14), three
// times the work per second the game was made for.
//
// Here each agent updates at most 50 times a second: a tick under 20 ms adds its time to the agent's account, and the
// update runs (with the time it covers) once the account is nearest a tick's worth. Between updates the agent keeps the
// velocity it was given, and its movement (performPhysics) still runs every tick, so it moves smoothly. Agents start
// at different points of the 20 ms, so their updates spread over the ticks. At the 50 fps cap every tick is 20 ms:
// every call runs, as before. DT_CROWD_EVERY_TICK (testing) turns the limit off. While agents are active the session log
// gets a count every 10 s (`[crowd]`: agents, updates asked for and run).
#include "hooks.h"
#include "log.h"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <unordered_map>

namespace
{
constexpr uint32_t AGameCrowdAgent_UpdatePendingVelocity = 0x038ADD70;  // void UpdatePendingVelocity(float DeltaTime)
constexpr float Tick = 0.02f;  // the game's design tick (50 Hz)

struct Agent
{
    float owed = 0;         // time since the last update (plus `bias` until the first update)
    float bias = 0;         // the start offset in `owed` (not real time: not passed to the game)
    uint64_t lastSeen = 0;  // call count when last seen (for forgetting destroyed agents)
};
std::unordered_map<uint32_t, Agent> gAgents;  // by actor address (Game Thread only)
uint64_t gCalls = 0, gRuns = 0;

const bool gEveryTick = getenv("DT_CROWD_EVERY_TICK") != nullptr;

PPC_FUNC(UpdatePendingVelocity)
{
    if (gEveryTick)
    {
        hooks::Original(AGameCrowdAgent_UpdatePendingVelocity)(ctx, base);
        return;
    }
    const uint32_t self = ctx.r[3].u32;
    const float dt = float(ctx.f[1].ps0);
    gCalls++;
    auto [it, fresh] = gAgents.try_emplace(self);
    Agent& a = it->second;
    if (fresh)
    {
        // (a start somewhere in the first tick, from the address: agents spawned together update on different ticks)
        const uint32_t h = (self >> 4) * 2654435761u;
        a.owed = a.bias = Tick * float(h >> 22) / 1024.0f;
    }
    a.lastSeen = gCalls;
    a.owed += dt;
    // Run when the account is nearer a whole tick than it would be after this tick's time is added again: at 60 fps
    // (16.7 ms) every tick runs, at 144 fps every third (20.8 ms), at the 50 cap and below every one.
    if (a.owed >= Tick - dt * 0.5f)
    {
        ctx.f[1].ps0 = double(a.owed - a.bias);
        a.owed = a.bias = 0;
        gRuns++;
        hooks::Original(AGameCrowdAgent_UpdatePendingVelocity)(ctx, base);
    }
    // Agents not seen for a while (destroyed; their address may come back as another actor, which only resets its phase).
    if ((gCalls & 4095) == 0)
        std::erase_if(gAgents, [](const auto& e) { return e.second.lastSeen + 20000 < gCalls; });
    {
        static uint64_t lastCalls = 0, lastRuns = 0;
        static auto lastLog = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        if (now - lastLog > std::chrono::seconds(10))
        {
            dtlog::Important("[crowd] %zu agents; %llu updates asked, %llu run (10 s)\n", gAgents.size(),
                (unsigned long long)(gCalls - lastCalls), (unsigned long long)(gRuns - lastRuns));
            lastCalls = gCalls, lastRuns = gRuns, lastLog = now;
        }
    }
}
DT_HOOK(AGameCrowdAgent_UpdatePendingVelocity, UpdatePendingVelocity, "AGameCrowdAgent::UpdatePendingVelocity");
} // namespace
