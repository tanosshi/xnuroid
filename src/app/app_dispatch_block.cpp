// dispatch_block_*: a block object that can be cancelled, waited for and observed. It wraps the app's block; cancelling
// stops a body that has not started, and completion counts once, whether the body ran or was skipped.
#include "app.hpp"

#include <chrono>
#include <condition_variable>

namespace app {
id block_copy(id b);
void block_release(id b);
void* block_invoke_ptr(id b);
namespace {

struct State {
    std::mutex mu;
    std::condition_variable cv;
    bool cancelled = false, done = false;
    std::vector<std::pair<void*, id>> observers;
};

struct Descriptor { unsigned long reserved, size; void (*copy)(void*, const void*); void (*dispose)(const void*); };
struct DispatchBlock { uintptr_t isa; int32_t flags, reserved; void (*invoke)(DispatchBlock*); const Descriptor* desc; id body; State* state; };
constexpr int32_t kHasCopyDispose = 1 << 25;

void (*g_async)(void* queue, id block) = nullptr;

void run(DispatchBlock* b) {
    State* s = b->state;
    bool skip;
    { std::lock_guard<std::mutex> l(s->mu); skip = s->cancelled; }
    if (!skip) reinterpret_cast<void (*)(id)>(block_invoke_ptr(b->body))(b->body);
    std::vector<std::pair<void*, id>> observers;
    {
        std::lock_guard<std::mutex> l(s->mu);
        s->done = true;
        observers.swap(s->observers);
    }
    s->cv.notify_all();
    for (auto& o : observers) { g_async(o.first, o.second); block_release(o.second); }
}

void copy_helper(void* to, const void* from) {
    static_cast<DispatchBlock*>(to)->body = block_copy(static_cast<const DispatchBlock*>(from)->body);
}
void dispose_helper(const void* p) {
    auto* b = static_cast<const DispatchBlock*>(p);
    block_release(b->body);
    for (auto& o : b->state->observers) block_release(o.second);
    delete b->state;
}
const Descriptor kDescriptor{0, sizeof(DispatchBlock), &copy_helper, &dispose_helper};

State* state_of(id block) {
    auto* b = reinterpret_cast<DispatchBlock*>(block);
    return b && block_invoke_ptr(block) == reinterpret_cast<void*>(&run) ? b->state : nullptr;
}

id create(unsigned long, id body) {
    if (!body) return nullptr;
    DispatchBlock b{0, kHasCopyDispose, 0, &run, &kDescriptor, body, new State};
    return block_copy(reinterpret_cast<id>(&b));
}
id create_with_qos(unsigned long flags, unsigned, int, id body) { return create(flags, body); }

void cancel(id block) {
    if (State* s = state_of(block)) { std::lock_guard<std::mutex> l(s->mu); s->cancelled = true; }
}
long test_cancel(id block) {
    State* s = state_of(block);
    if (!s) return 0;
    std::lock_guard<std::mutex> l(s->mu);
    return s->cancelled;
}
// The timeout is a dispatch_time_t: 0 is now, all ones is forever, otherwise nanoseconds on the monotonic clock.
long wait(id block, uint64_t timeout) {
    State* s = state_of(block);
    if (!s) return 0;
    std::unique_lock<std::mutex> l(s->mu);
    auto finished = [s] { return s->done; };
    if (timeout == ~0ull) { s->cv.wait(l, finished); return 0; }
    const std::chrono::steady_clock::time_point until{std::chrono::nanoseconds(timeout)};
    return s->cv.wait_until(l, until, finished) ? 0 : 1;
}
void notify(id block, void* queue, id observer) {
    State* s = state_of(block);
    if (!s || !observer) return;
    {
        std::lock_guard<std::mutex> l(s->mu);
        if (!s->done) { s->observers.emplace_back(queue, block_copy(observer)); return; }
    }
    g_async(queue, observer);
}
void perform(unsigned long, id body) { if (body) reinterpret_cast<void (*)(id)>(block_invoke_ptr(body))(body); }

}  // namespace

void register_dispatch_block_symbols(std::unordered_map<std::string, void*>& m) {
    g_async = reinterpret_cast<void (*)(void*, id)>(m["_dispatch_async"]);
    m["_dispatch_block_create"] = reinterpret_cast<void*>(&create);
    m["_dispatch_block_create_with_qos_class"] = reinterpret_cast<void*>(&create_with_qos);
    m["_dispatch_block_perform"] = reinterpret_cast<void*>(&perform);
    m["_dispatch_block_cancel"] = reinterpret_cast<void*>(&cancel);
    m["_dispatch_block_testcancel"] = reinterpret_cast<void*>(&test_cancel);
    m["_dispatch_block_wait"] = reinterpret_cast<void*>(&wait);
    m["_dispatch_block_notify"] = reinterpret_cast<void*>(&notify);
}
}  // namespace app
