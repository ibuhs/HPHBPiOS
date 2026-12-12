// Harry Potter and the Half-Blood Prince: game-specific host code.
//
// Every address belongs to default.xex 0.0.0.1 (title 454107FA, media 15BE2331),
// as pinned in disc-manifest.json.

#include "hphbp_pch.h"

#include <sched.h>
#include <time.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>

#include <rex/kernel/object/kernel_thread.h>

namespace {

uint32_t LoadWord(const uint8_t* base, uint32_t address) {
  uint32_t value;
  std::memcpy(&value, base + address, sizeof(value));
  return __builtin_bswap32(value);
}

}  // namespace

// The game's semaphore class (sub_822D0600 creates, sub_822D06B8 waits, sub_822D07E8 posts; +0
// kernel handle, +4 count) is used for handshakes in which both threads wait on the same
// semaphore. The flipper thread sub_824D6C18 posts "started" and then waits on that semaphore for
// its first frame, while the main thread is already waiting for "started" in sub_824D6D10; each
// later frame passes it back and forth the same way. The console gives a released semaphore to
// the threads already waiting as part of the release. A host semaphore only wakes them, so the
// poster could come around and take its own post first: the flipper then drew a frame before the
// texture manager was set up and walked an empty texture list forever (a black screen), or ended
// Direct3D's predicated tiling before the main thread had begun it (a null read).
//
// So threads take places in a queue here, in the order they arrive, and a post goes to the first
// one. A thread calls the game's own wait only once a post is its own, so the kernel semaphore and
// the count stay as the game expects.
//
// The frame hand-off between the main thread and the flipper needs one rule more. The flipper
// posts "scene taken" early in its frame and waits for the next frame at the end of it. Drawing a
// simple frame takes about 150 microseconds here, so it could be back before the main thread had
// begun to wait, take that post itself and draw a scene that nobody had prepared: the screen's
// "clear and begin tiling" flags were gone, and Direct3D's EndTiling read a null render target. On
// that semaphore a thread never takes a post of its own.
namespace {

constexpr uint32_t kFrameHandOff = 0x827B7B20;

struct Waiter {
  std::condition_variable wake;
  bool granted = false;
};

struct SemaphoreQueue {
  bool known = false;
  uint32_t available = 0;  // posts that no thread was waiting for
  std::thread::id poster;  // who made the last of them
  std::deque<Waiter*> waiters;
};

struct SemaphoreShard {
  std::mutex mutex;
  std::unordered_map<uint32_t, SemaphoreQueue> queues;  // by guest address

  // Call with the mutex held. A semaphore seen for the first time starts from the game's count.
  SemaphoreQueue& Queue(const uint8_t* base, uint32_t semaphore) {
    SemaphoreQueue& queue = queues[semaphore];
    if (!queue.known) {
      queue.known = true;
      const int32_t count = static_cast<int32_t>(LoadWord(base, semaphore + 4));
      queue.available = count > 0 ? static_cast<uint32_t>(count) : 0;
    }
    return queue;
  }
};

SemaphoreShard& ShardFor(uint32_t semaphore) {
  static std::array<SemaphoreShard, 64> shards;
  return shards[(semaphore >> 4) % shards.size()];
}

constexpr uint32_t kWaitForever = 0xFFFFFFFF;
constexpr int64_t kWaitTimedOut = -2;  // what the game's wait returns for WAIT_TIMEOUT

}  // namespace

REX_EXTERN(__imp__sub_822D0600);
REX_HOOK_RAW(sub_822D0600) {
  const uint32_t semaphore = ctx.r3.u32;
  __imp__sub_822D0600(ctx, base);
  if (ctx.r3.u32 != 0) {
    SemaphoreShard& shard = ShardFor(semaphore);
    std::lock_guard lock(shard.mutex);
    shard.queues[semaphore].known = false;  // a new semaphore, perhaps where an old one was
  }
}

REX_EXTERN(sub_823EFC68);  // GetTickCount
REX_EXTERN(__imp__sub_822D06B8);
REX_HOOK_RAW(sub_822D06B8) {
  const uint32_t semaphore = ctx.r3.u32;
  const uint64_t timeout_pointer = ctx.r4.u64;
  const uint32_t timeout = LoadWord(base, ctx.r4.u32);

  // A finite timeout is an absolute tick count, offset by 10,000.
  uint32_t wait_ms = timeout;
  if (timeout != 0 && timeout != kWaitForever) {
    const uint64_t return_address = ctx.lr;
    sub_823EFC68(ctx, base);
    const uint32_t now = ctx.r3.u32 + 10000;
    wait_ms = timeout > now ? timeout - now : 0;
    ctx.r3.u64 = semaphore;
    ctx.r4.u64 = timeout_pointer;
    ctx.lr = return_address;
  }

  SemaphoreShard& shard = ShardFor(semaphore);
  {
    std::unique_lock lock(shard.mutex);
    SemaphoreQueue& queue = shard.Queue(base, semaphore);
    const bool own_post =
        semaphore == kFrameHandOff && queue.poster == std::this_thread::get_id();
    if (queue.available > 0 && !own_post) {
      --queue.available;
    } else {
      Waiter self;
      if (wait_ms != 0) {
        queue.waiters.push_back(&self);
        // In slices, so that closing the title can stop a thread that waits here.
        using rex::kernel::KernelThread;
        const auto started = std::chrono::steady_clock::now();
        const auto limit = std::chrono::milliseconds(wait_ms);
        auto left = [&] {
          const auto slice = std::chrono::steady_clock::duration(std::chrono::milliseconds(100));
          return wait_ms == kWaitForever
                     ? slice
                     : std::min(slice, started + limit - std::chrono::steady_clock::now());
        };
        while (!self.wake.wait_for(lock, left(), [&] { return self.granted; })) {
          if (KernelThread::IsStopPending()) {
            std::erase(queue.waiters, &self);
            lock.unlock();
            KernelThread::CheckStop();  // ends the thread
            lock.lock();
            queue.waiters.push_back(&self);
          }
          if (wait_ms != kWaitForever && left() <= left().zero()) {
            break;
          }
        }
      }
      if (!self.granted) {
        std::erase(queue.waiters, &self);
        ctx.r3.s64 = kWaitTimedOut;
        return;
      }
    }
  }
  __imp__sub_822D06B8(ctx, base);
}

REX_EXTERN(__imp__sub_822D07E8);
REX_HOOK_RAW(sub_822D07E8) {
  const uint32_t semaphore = ctx.r3.u32;
  SemaphoreShard& shard = ShardFor(semaphore);
  // Held across the game's own post, so that the count and the queue change together.
  std::lock_guard lock(shard.mutex);
  SemaphoreQueue& queue = shard.Queue(base, semaphore);
  uint32_t posts = ctx.r4.u32;
  __imp__sub_822D07E8(ctx, base);
  for (; posts > 0 && !queue.waiters.empty(); --posts) {
    Waiter* next = queue.waiters.front();
    queue.waiters.pop_front();
    next->granted = true;
    next->wake.notify_one();
  }
  if (posts > 0) {
    queue.available += posts;
    queue.poster = std::this_thread::get_id();
  }
}

// The XDK Direct3D library waits for the GPU (swaps, ring buffer space, fences) in loops that call
// sub_823C2F38 with a wait record on the stack. It pauses with 32 db16cyc instructions (about
// 2,000 cycles on the console), checks for a GPU hang and returns 1 to keep waiting. The pause
// translates to nothing, so the render thread spun for the rest of every frame in the swap's wait.
// A check that says "keep waiting" yields during the first millisecond of a wait, so short waits
// end as soon as the GPU catches up, and sleeps 0.1 ms at a time after that. The record's start
// tick moves whenever the GPU makes progress, so a wait counts as new after a pause in the checks
// instead.
REX_EXTERN(__imp__sub_823C2F38);
REX_HOOK_RAW(sub_823C2F38) {
  using Clock = std::chrono::steady_clock;
  thread_local uint32_t wait_record = 0;
  thread_local Clock::time_point wait_started;
  thread_local Clock::time_point last_check;
  const uint32_t record = ctx.r3.u32;
  __imp__sub_823C2F38(ctx, base);
  if (ctx.r3.u32 == 0) {
    return;
  }
  const auto now = Clock::now();
  if (record != wait_record || now - last_check > std::chrono::milliseconds(2)) {
    wait_record = record;
    wait_started = now;
  }
  last_check = now;
  if (now - wait_started < std::chrono::milliseconds(1)) {
    sched_yield();
  } else {
    const timespec pause = {0, 100000};
    nanosleep(&pause, nullptr);
  }
}

// The main loop (sub_825697D0) runs sub_825671A0, which starts a frame only when one is due, and
// otherwise calls this pause and asks again: 4,096 db16cyc instructions, about 20 microseconds on
// the console. They translate to nothing, so the main thread spun until the next frame was due
// (72% of a core in play and 91% in the menus on the phone). sub_8254D850 uses the same pause.
REX_HOOK_RAW(sub_82567AD8) {
  const timespec pause = {0, 100000};
  nanosleep(&pause, nullptr);
}
