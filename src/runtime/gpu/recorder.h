// Command recording on a thread of its own.
//
// The renderer's thread (the GPU thread, or the game's rendering thread without gpu.async) works out what each GX2
// command needs and hands the Vulkan calls over as small closures; the recorder thread replays them, in order, into the
// frame's command buffer. Recording (binding pipelines, descriptor sets, vertex buffers, dynamic state, the draws, layout
// barriers, copies) and descriptor set allocation and writes then run beside the next draws' preparation.
//
// Rules:
// - Every Vulkan command for the frame's command buffer goes through Record (never vkCmd* on Device::Cmd() directly),
//   except Device's own Present and submit code, which runs after Drain.
// - Closures capture by value: they run later, on another thread. Handles stay valid until then: resources are freed
//   frames after their last use, and every submit drains first.
// - Drain before the command buffer is ended (Device's submit hook does) and before anything waits for recorded work.
// - One producer at a time (the renderer's lock).
#pragma once

#include "vulkan.h"

#include <cstddef>
#include <cstdint>
#include <new>
#include <type_traits>
#include <utility>

namespace gpu::rec
{
// Start the recorder thread (`threaded` false: closures run at once, on the caller's thread: DT_SERIAL_RECORD).
void Start(bool threaded);
void Stop();
bool Threaded();

// Wait until everything handed over so far has been recorded.
void Drain();

// Since the last call: the recorder's time recording, the time spent waiting for it in Drain, its wake-ups from sleep,
// the entries recorded.
struct Stats
{
    double busyMs = 0, drainMs = 0;
    uint64_t wakes = 0, entries = 0;
};
Stats TakeStats();

namespace detail
{
using Thunk = void (*)(void* closure, VkCommandBuffer cmd);
// Room for a closure of `size` bytes; the entry is published by Commit.
void* Reserve(size_t size, Thunk thunk);
void Commit();
VkCommandBuffer Current();  // the frame's command buffer (serial mode)
extern bool gThreaded;
}

// Record `f(VkCommandBuffer)` into the frame's command buffer, after everything recorded before it.
template <class F>
void Record(F&& f)
{
    using Fn = std::decay_t<F>;
    if (!detail::gThreaded)
    {
        f(detail::Current());
        return;
    }
    static_assert(alignof(Fn) <= 16, "closure over-aligned");
    void* p = detail::Reserve(sizeof(Fn), [](void* c, VkCommandBuffer cmd) {
        Fn& fn = *static_cast<Fn*>(c);
        fn(cmd);
        fn.~Fn();
    });
    new (p) Fn(std::forward<F>(f));
    detail::Commit();
}
}
