// Command recording on a thread of its own (see recorder.h).
#include "recorder.h"

#include "device.h"
#include "../log.h"
#include "../platform.h"
#include "../trace.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace gpu::rec
{
namespace detail
{
bool gThreaded = false;
}

namespace
{
// A ring of entries: a 16-byte header, then the closure. Positions count bytes since the start and only grow.
constexpr size_t RingSize = 32u << 20;
constexpr size_t HeaderSize = 16;

struct Header
{
    detail::Thunk thunk;  // null: skip to the ring's start (a wrap) or, with size 0, set the command buffer
    uint32_t size;        // the whole entry, header included
    uint32_t kind;        // 0 closure, 1 wrap, 2 command buffer (in the closure's place)
};
static_assert(sizeof(Header) <= HeaderSize);

alignas(64) uint8_t* gRing = nullptr;
alignas(64) std::atomic<uint64_t> gWritten{ 0 };  // published by the producer
alignas(64) std::atomic<uint64_t> gRead{ 0 };     // consumed by the recorder
alignas(64) uint64_t gWritePos = 0;               // the producer's own position (published at Commit)
uint64_t gEpoch = ~0ull;                          // the command buffer the recorder was last handed (CommandEpoch)
std::atomic<bool> gStop{ false };
// Wake-ups only when the other side sleeps (a notify is a system call): the recorder waiting for entries, the producer
// waiting in Drain. Both sides use sequentially consistent stores and loads, so a sleeper is never missed.
alignas(64) std::atomic<bool> gRecorderSleeps{ false };
alignas(64) std::atomic<bool> gProducerSleeps{ false };
// Statistics (TakeStats): the recorder's time recording, its wake-ups, the producer's time waiting in Drain.
std::atomic<uint64_t> gBusyNs{ 0 }, gWakes{ 0 }, gDrainNs{ 0 }, gEntries{ 0 };
std::atomic<bool> gRunning{ false };

Device& Dev() { return GetDevice(); }

// Room for `bytes` (16-aligned) at the write position, wrapping to the start when it does not fit before the end.
uint8_t* Claim(size_t bytes)
{
    size_t at = size_t(gWritePos % RingSize);
    if (at + bytes > RingSize)
    {
        // A wrap entry fills the rest; the next entry starts at offset 0.
        const size_t rest = RingSize - at;
        while (gWritePos + rest + bytes - gRead.load(std::memory_order_acquire) > RingSize)
            std::this_thread::yield();
        auto* h = reinterpret_cast<Header*>(gRing + at);
        h->thunk = nullptr, h->size = uint32_t(rest), h->kind = 1;
        gWritePos += rest;
        at = 0;
    }
    // Full: wait for the recorder (it records far faster than draws are prepared, so this is rare).
    while (gWritePos + bytes - gRead.load(std::memory_order_acquire) > RingSize)
        std::this_thread::yield();
    return gRing + at;
}

void Publish()
{
    gWritten.store(gWritePos, std::memory_order_seq_cst);
    if (gRecorderSleeps.load(std::memory_order_seq_cst))
        gWritten.notify_one();
}

uint64_t NowNs()
{
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

void RecorderThread()
{
    trace::RegisterThread("Recorder", nullptr);
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    uint64_t read = 0;
    for (;;)
    {
        uint64_t written = gWritten.load(std::memory_order_acquire);
        if (written == read)
        {
            // Spin briefly (draws arrive microseconds apart), then sleep until the producer publishes.
            for (int spin = 0; spin < 2000 && written == read; spin++)
            {
#if defined(__x86_64__) || defined(_M_X64)
                __builtin_ia32_pause();
#endif
                written = gWritten.load(std::memory_order_acquire);
            }
            if (written == read)
            {
                if (gStop.load(std::memory_order_acquire))
                    break;
                gRecorderSleeps.store(true, std::memory_order_seq_cst);
                if (gWritten.load(std::memory_order_seq_cst) == read)
                    gWritten.wait(read, std::memory_order_seq_cst);
                gRecorderSleeps.store(false, std::memory_order_relaxed);
                gWakes.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
        }
        const uint64_t start = NowNs();
        uint64_t entries = 0;
        while (read != written)
        {
            entries++;
            uint8_t* p = gRing + size_t(read % RingSize);
            const Header h = *reinterpret_cast<const Header*>(p);
            if (h.kind == 0)
                h.thunk(p + HeaderSize, cmd);
            else if (h.kind == 2)
                memcpy(&cmd, p + HeaderSize, sizeof(cmd));
            read += h.size;
        }
        gBusyNs.fetch_add(NowNs() - start, std::memory_order_relaxed);
        gEntries.fetch_add(entries, std::memory_order_relaxed);
        gRead.store(read, std::memory_order_seq_cst);
        if (gProducerSleeps.load(std::memory_order_seq_cst))
            gRead.notify_all();
    }
    gRunning.store(false, std::memory_order_release);
    gRunning.notify_all();
}
}

namespace detail
{
VkCommandBuffer Current() { return Dev().Cmd(); }

void* Reserve(size_t size, Thunk thunk)
{
    // A new command buffer since the last entry (a new frame, or a submit in between): hand it over first.
    if (Dev().CommandEpoch() != gEpoch)
    {
        gEpoch = Dev().CommandEpoch();
        uint8_t* p = Claim(HeaderSize + 16);
        auto* h = reinterpret_cast<Header*>(p);
        h->thunk = nullptr, h->size = uint32_t(HeaderSize + 16), h->kind = 2;
        const VkCommandBuffer cmd = Dev().Cmd();
        memcpy(p + HeaderSize, &cmd, sizeof(cmd));
        gWritePos += HeaderSize + 16;
    }
    const size_t bytes = (HeaderSize + size + 15) & ~size_t(15);
    uint8_t* p = Claim(bytes);
    auto* h = reinterpret_cast<Header*>(p);
    h->thunk = thunk, h->size = uint32_t(bytes), h->kind = 0;
    gWritePos += bytes;
    return p + HeaderSize;
}

void Commit() { Publish(); }
}

void Start(bool threaded)
{
    detail::gThreaded = threaded && !getenv("DT_SERIAL_RECORD");
    dtlog::Important("[gpu] command recording %s\n", detail::gThreaded ? "on its own thread" : "on the drawing thread");
    if (!detail::gThreaded)
        return;
    gRing = static_cast<uint8_t*>(operator new(RingSize, std::align_val_t(64)));
    gRunning.store(true);
    platform::StartThread(RecorderThread, 1 << 20);
}

bool Threaded() { return detail::gThreaded; }

void Drain()
{
    if (!detail::gThreaded)
        return;
    const uint64_t target = gWritePos;
    if (gRead.load(std::memory_order_acquire) >= target)
        return;
    const uint64_t start = NowNs();
    for (int spin = 0; gRead.load(std::memory_order_acquire) < target; spin++)
    {
        if (spin < 4000)
        {
#if defined(__x86_64__) || defined(_M_X64)
            __builtin_ia32_pause();
#endif
            continue;
        }
        gProducerSleeps.store(true, std::memory_order_seq_cst);
        const uint64_t seen = gRead.load(std::memory_order_seq_cst);
        if (seen < target)
            gRead.wait(seen, std::memory_order_seq_cst);
        gProducerSleeps.store(false, std::memory_order_relaxed);
    }
    gDrainNs.fetch_add(NowNs() - start, std::memory_order_relaxed);
}

Stats TakeStats()
{
    Stats s;
    s.busyMs = double(gBusyNs.exchange(0)) / 1e6;
    s.drainMs = double(gDrainNs.exchange(0)) / 1e6;
    s.wakes = gWakes.exchange(0);
    s.entries = gEntries.exchange(0);
    return s;
}

void Stop()
{
    if (!detail::gThreaded || !gRunning.load())
        return;
    // An empty entry wakes the thread; with gStop set it exits once idle (it holds nothing that needs waiting for).
    gStop.store(true, std::memory_order_release);
    Record([](VkCommandBuffer) {});
    Drain();
}
}
