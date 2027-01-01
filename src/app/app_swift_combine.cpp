// Combine and the Dispatch overlay for apps running on the iOS Swift runtime.
//
// Every publisher value, whatever its Swift type, is one reference to a native object whose first field is a Node. That
// keeps operators uniform: `self` arrives as the address of that reference.
#include <algorithm>
#include <memory>

#include "app_swift_abi.hpp"

namespace app::swift {
namespace {

using Receive = std::function<void(const void*)>;
struct Subscription { Receive receive; std::function<void()> cancel; bool live = true; };
using Token = std::shared_ptr<Subscription>;
struct Node {
    virtual ~Node() = default;
    virtual Token subscribe(Receive r) = 0;
};
using NodeRef = std::shared_ptr<Node>;
struct Object { Meta isa; uint64_t refs; NodeRef* node; void* extra; };

auto retain_ref() { static auto f = runtime<void* (*)(const void*)>("_swift_retain"); return f; }
auto release_ref() { static auto f = runtime<void (*)(const void*)>("_swift_release"); return f; }

SWIFTCC void object_destroy(SELF Object* self) {
    static auto dealloc = runtime<void (*)(void*, size_t, size_t)>("_swift_deallocClassInstance");
    delete self->node;
    dealloc(self, sizeof(Object), 15);
}
Object* wrap(NodeRef n) {
    static Meta type = native_class("_TtC7Combine5_Node", sizeof(Object), reinterpret_cast<void*>(&object_destroy));
    static auto make = runtime<Object* (*)(Meta, size_t, size_t)>("_swift_allocObject");
    Object* o = make(type, sizeof(Object), 15);
    o->node = new NodeRef(std::move(n));
    o->extra = nullptr;
    return o;
}
NodeRef node(Object* const* self) { return *self && (*self)->node ? *(*self)->node : nullptr; }

// A retained copy of a value of any type, for operators that deliver later than they receive.
struct Value {
    Meta type;
    void* data;
    Value(const void* v, Meta t) : type(t), data(malloc(vwt(t).size + 16)) { vwt(t).init_copy(data, v, t); }
    ~Value() { vwt(type).destroy(data, type); free(data); }
    Value(const Value&) = delete;
};
// A Swift closure; the context is released with the last copy.
struct Closure {
    void* fn;
    std::shared_ptr<void> context;
    Closure(void* f, void* c) : fn(f), context(c ? retain_ref()(c) : nullptr, [](void* p) { if (p) release_ref()(p); }) {}
    void call(const void* v) const { reinterpret_cast<SWIFTCC void (*)(const void*, SELF void*)>(fn)(v, context.get()); }
    void map(void* out, const void* v) const { reinterpret_cast<SWIFTCC void (*)(OUT void*, const void*, SELF void*)>(fn)(out, v, context.get()); }
    bool same(const void* a, const void* b) const { return reinterpret_cast<SWIFTCC bool (*)(const void*, const void*, SELF void*)>(fn)(a, b, context.get()); }
};

// The Output type of a publisher, from its witness table.
Meta output_of(Meta self, const void* publisher_witnesses) {
    static auto get = runtime<SWIFTCC Data (*)(uintptr_t, const void*, Meta, const void*, const void*)>("_swift_getAssociatedTypeWitness");
    static void* base = resolve_symbol("_$s7Combine9PublisherTL");
    static void* output = resolve_symbol("_$s6Output7Combine9PublisherPTl");
    return reinterpret_cast<Meta>(get(0, publisher_witnesses, self, base, output).w0);
}

struct Subject : Node {
    std::mutex mu;
    std::vector<Token> subscribers;
    Token subscribe(Receive r) override {
        auto t = std::make_shared<Subscription>();
        t->receive = std::move(r);
        std::lock_guard<std::mutex> l(mu);
        subscribers.push_back(t);
        return t;
    }
    void send(const void* v) {
        std::vector<Token> now;
        {
            std::lock_guard<std::mutex> l(mu);
            subscribers.erase(std::remove_if(subscribers.begin(), subscribers.end(), [](const Token& t) { return !t->live; }), subscribers.end());
            now = subscribers;
        }
        for (auto& t : now) if (t->live) t->receive(v);
    }
};
struct Current : Subject {
    std::shared_ptr<Value> value;
    Token subscribe(Receive r) override {
        auto keep = value;
        Token t = Subject::subscribe(r);
        if (keep) t->receive(keep->data);
        return t;
    }
    void set(const void* v, Meta type) {
        auto next = std::make_shared<Value>(v, type);
        send(next->data);               // @Published publishes in willSet
        value = next;
    }
};
struct Operator : Node {
    std::function<Token(Receive)> attach;
    explicit Operator(std::function<Token(Receive)> a) : attach(std::move(a)) {}
    Token subscribe(Receive r) override { return attach(std::move(r)); }
};
Object* make_operator(std::function<Token(Receive)> a) { return wrap(std::make_shared<Operator>(std::move(a))); }

std::mutex g_will_change_mu;
std::unordered_map<const void*, std::shared_ptr<Subject>> g_will_change;   // per ObservableObject instance
std::shared_ptr<Subject> will_change(const void* object, bool create) {
    std::lock_guard<std::mutex> l(g_will_change_mu);
    auto it = g_will_change.find(object);
    if (it != g_will_change.end()) return it->second;
    return create ? g_will_change[object] = std::make_shared<Subject>() : nullptr;
}

SWIFTCC void cancellable_destroy(SELF Object* self);
Meta cancellable_type() {
    static Meta m = native_class("_TtC7Combine14AnyCancellable", sizeof(Object), reinterpret_cast<void*>(&cancellable_destroy),
                                 resolve_symbol("_$s7Combine14AnyCancellableCMn"));
    return m;
}
void cancel(Object* c) {
    auto* t = static_cast<Token*>(c->extra);
    c->extra = nullptr;
    if (!t) return;
    (*t)->live = false;
    if ((*t)->cancel) (*t)->cancel();
    delete t;
}
SWIFTCC void cancellable_destroy(SELF Object* self) {
    static auto dealloc = runtime<void (*)(void*, size_t, size_t)>("_swift_deallocClassInstance");
    cancel(self);
    dealloc(self, sizeof(Object), 15);
}
Object* cancellable(Token t) {
    static auto make = runtime<Object* (*)(Meta, size_t, size_t)>("_swift_allocObject");
    Object* o = make(cancellable_type(), sizeof(Object), 15);
    o->node = nullptr;
    o->extra = new Token(std::move(t));
    return o;
}

}  // namespace

// ---- Published ----
SWIFT_FN("_$s7Combine9PublishedV12initialValueACyxGx_tcfC", void, OUT Object** out, void* v, Meta type) {
    auto c = std::make_shared<Current>();
    c->value = std::make_shared<Value>(v, type);
    vwt(type).destroy(v, type);
    *out = wrap(c);
}
static Object* published_storage(void* instance, void* key_path) {
    static auto get = runtime<SWIFTCC void (*)(OUT void*, void* const*, void*)>("_swift_getAtKeyPath");
    Object* o = nullptr;
    get(&o, &instance, key_path);
    return o;
}
SWIFT_FN("_$s7Combine9PublishedV18_enclosingInstance7wrapped7storagexqd___s24ReferenceWritableKeyPathCyqd__xGAHyqd__ACyxGGtcRld__CluigZ", void, OUT void* out, void* instance, void*, void* storage) {
    Object* o = published_storage(instance, storage);
    auto v = static_cast<Current*>(o->node->get())->value;
    vwt(v->type).init_copy(out, v->data, v->type);
    release_ref()(o);
}
SWIFT_FN("_$s7Combine9PublishedV18_enclosingInstance7wrapped7storagexqd___s24ReferenceWritableKeyPathCyqd__xGAHyqd__ACyxGGtcRld__CluisZ", void, void* v, void* instance, void* wrapped, void* storage) {
    Object* o = published_storage(instance, storage);
    auto current = std::static_pointer_cast<Current>(*o->node);
    const Meta type = current->value->type;
    if (auto w = will_change(instance, false)) w->send(nullptr);
    current->set(v, type);
    vwt(type).destroy(v, type);
    release_ref()(o);
    for (void* owned : {instance, wrapped, storage}) release_ref()(owned);
}
SWIFT_FN("_$s7Combine9PublishedV14projectedValueAC9PublisherVyx_Gvg", void, OUT Object** out, Meta, SELF Object** self) { *out = wrap(node(self)); }

// ---- ObservableObject ----
static Object* will_change_publisher(const void* object) { return wrap(will_change(object, true)); }
SWIFT_FN("_$s7Combine16ObservableObjectPA2A0bC9PublisherC0c10WillChangeD0RtzrlE06objecteF0AEvg", Object*, Meta, void*, SELF void** self) { return will_change_publisher(*self); }
SWIFT_FN("_$s7Combine25ObservableObjectPublisherC4sendyyF", void, SELF Object* self) { static_cast<Subject*>(self->node->get())->send(nullptr); }

// ---- subjects ----
SWIFT_FN("_$s7Combine18PassthroughSubjectCACyxq_Gycfc", Object*, SELF Object* self) { self->node = new NodeRef(std::make_shared<Subject>()); self->extra = nullptr; return self; }
SWIFT_FN("_$s7Combine18PassthroughSubjectC4sendyyxF", void, const void* v, SELF Object* self) { static_cast<Subject*>(self->node->get())->send(v); }
SWIFT_FN("_$s7Combine19CurrentValueSubjectCyACyxq_Gxcfc", Object*, void* v, SELF Object* self) {
    const Meta type = reinterpret_cast<Meta>(self->isa[10]);
    auto c = std::make_shared<Current>();
    c->value = std::make_shared<Value>(v, type);
    vwt(type).destroy(v, type);
    self->node = new NodeRef(c);
    self->extra = nullptr;
    return self;
}
SWIFT_FN("_$s7Combine19CurrentValueSubjectC5valuexvs", void, void* v, SELF Object* self) {
    const Meta type = reinterpret_cast<Meta>(self->isa[10]);
    auto* c = static_cast<Current*>(self->node->get());
    c->value = std::make_shared<Value>(v, type);
    c->send(c->value->data);
    vwt(type).destroy(v, type);
}

// ---- operators ----
SWIFT_FN("_$s7Combine9PublisherPAAE010eraseToAnyB0AA0eB0Vy6OutputQz7FailureQzGyF", Object*, Meta, void*, SELF Object** self) { return wrap(node(self)); }
SWIFT_FN("_$s7Combine9PublisherPAAE3mapyAA10PublishersO3MapVy_xqd__Gqd__6OutputQzclF", void, OUT Object** out, void* fn, void* context, Meta, Meta result, void*, SELF Object** self) {
    *out = make_operator([up = node(self), f = Closure(fn, context), result](Receive r) {
        return up->subscribe([f, result, r](const void* v) {
            auto* t = static_cast<char*>(alloca(vwt(result).size + 16));
            f.map(t, v);
            r(t);
            vwt(result).destroy(t, result);
        });
    });
}
SWIFT_FN("_$s7Combine9PublisherPAAE10compactMapyAA10PublishersO07CompactD0Vy_xqd__Gqd__Sg6OutputQzclF", void, OUT Object** out, void* fn, void* context, Meta, Meta result, void*, SELF Object** self) {
    *out = make_operator([up = node(self), f = Closure(fn, context), result](Receive r) {
        return up->subscribe([f, result, r](const void* v) {
            auto* t = static_cast<char*>(alloca(vwt(result).size + 32));
            f.map(t, v);
            if (vwt(result).get_tag(t, 1, result)) return;
            r(t);
            vwt(result).destroy(t, result);
        });
    });
}
static Object* remove_duplicates(NodeRef up, Meta type, std::function<bool(const void*, const void*)> same) {
    return make_operator([up, type, same](Receive r) {
        auto last = std::make_shared<std::shared_ptr<Value>>();
        return up->subscribe([=](const void* v) {
            if (*last && same((*last)->data, v)) return;
            *last = std::make_shared<Value>(v, type);
            r(v);
        });
    });
}
SWIFT_FN("_$s7Combine9PublisherPAAE16removeDuplicates2byAA10PublishersO06RemoveD0Vy_xGSb6OutputQz_ALtc_tF", void, OUT Object** out, void* fn, void* context, Meta type, void* witnesses, SELF Object** self) {
    *out = remove_duplicates(node(self), output_of(type, witnesses), [f = Closure(fn, context)](const void* a, const void* b) { return f.same(a, b); });
}
SWIFT_FN("_$s7Combine9PublisherPAASQ6OutputRpzrlE16removeDuplicatesAA10PublishersO06RemoveE0Vy_xGyF", void, OUT Object** out, Meta type, void* witnesses, void* const* equatable, SELF Object** self) {
    const Meta output = output_of(type, witnesses);
    auto equal = reinterpret_cast<SWIFTCC bool (*)(const void*, const void*, Meta, const void*, SELF Meta)>(equatable[1]);
    *out = remove_duplicates(node(self), output, [=](const void* a, const void* b) { return equal(a, b, output, equatable, output); });
}
SWIFT_FN("_$s7Combine9PublisherPAAE9dropFirstyAA10PublishersO4DropVy_xGSiF", void, OUT Object** out, long count, Meta, void*, SELF Object** self) {
    *out = make_operator([up = node(self), count](Receive r) {
        auto left = std::make_shared<std::atomic<long>>(count);
        return up->subscribe([left, r](const void* v) { if (left->fetch_sub(1) <= 0) r(v); });
    });
}
static Token deliver_on_main(const NodeRef& up, Meta type, Receive r) {
    auto live = std::make_shared<std::atomic<bool>>(true);
    Token t = up->subscribe([type, r, live](const void* v) {
        auto keep = std::make_shared<Value>(v, type);
        post_main([keep, r, live] { if (*live) r(keep->data); });
    });
    auto inner = t->cancel;
    t->cancel = [live, inner] { *live = false; if (inner) inner(); };
    return t;
}
SWIFT_FN("_$s7Combine9PublisherPAAE7receive2on7optionsAA10PublishersO9ReceiveOnVy_xqd__Gqd___16SchedulerOptionsQyd__SgtAA0I0Rd__lF", void, OUT Object** out, void*, void*, Meta type, Meta, void* witnesses, void*, SELF Object** self) {
    *out = make_operator([up = node(self), output = output_of(type, witnesses)](Receive r) { return deliver_on_main(up, output, r); });
}
SWIFT_FN("_$s7Combine9PublisherPAAE8throttle3for9scheduler6latestAA10PublishersO8ThrottleVy_xqd__G17SchedulerTimeType_6StrideQYd___qd__SbtAA0I0Rd__lF", void, OUT Object** out, const double* interval, void*, bool latest, Meta type, Meta, void* witnesses, void*, SELF Object** self) {
    *out = make_operator([up = node(self), output = output_of(type, witnesses), seconds = *interval, latest](Receive r) {
        struct State { std::shared_ptr<Value> pending; double next = 0; bool armed = false; };
        auto s = std::make_shared<State>();
        return deliver_on_main(up, output, [=](const void* v) {
            const double now = now_s();
            if (now >= s->next && !s->armed) { s->next = now + seconds; r(v); return; }
            if (latest || !s->pending) s->pending = std::make_shared<Value>(v, output);
            if (s->armed) return;
            s->armed = true;
            post_main([=] {
                auto p = std::move(s->pending);
                s->pending = nullptr;
                s->armed = false;
                s->next = now_s() + seconds;
                if (p) r(p->data);
            }, std::max(0.0, s->next - now));
        });
    });
}
SWIFT_FN("_$s7Combine9PublisherPAAE13combineLatestyAA10PublishersO0aD0Vy_xqd__Gqd__AaBRd__7FailureQyd__AJRtzlF", void, OUT Object** out, Object** other, Meta type, Meta other_type, void* witnesses, void* other_witnesses, SELF Object** self) {
    *out = make_operator([a = node(self), b = node(other), ta = output_of(type, witnesses), tb = output_of(other_type, other_witnesses)](Receive r) {
        struct State { std::shared_ptr<Value> a, b; };
        auto s = std::make_shared<State>();
        auto emit = [=] {
            auto x = s->a, y = s->b;
            if (!x || !y) return;
            const size_t at = (vwt(ta).size + align_mask(tb)) & ~align_mask(tb);
            auto* t = static_cast<char*>(alloca(at + vwt(tb).size + 16));
            vwt(ta).init_copy(t, x->data, ta);
            vwt(tb).init_copy(t + at, y->data, tb);
            r(t);
            vwt(ta).destroy(t, ta);
            vwt(tb).destroy(t + at, tb);
        };
        Token first = a->subscribe([=](const void* v) { s->a = std::make_shared<Value>(v, ta); emit(); });
        Token second = b->subscribe([=](const void* v) { s->b = std::make_shared<Value>(v, tb); emit(); });
        auto both = std::make_shared<Subscription>();
        both->cancel = [first, second] { for (auto& t : {first, second}) { t->live = false; if (t->cancel) t->cancel(); } };
        return both;
    });
}
SWIFT_FN("_$s7Combine9PublisherPAAs5NeverO7FailureRtzrlE4sink12receiveValueAA14AnyCancellableCy6OutputQzc_tF", Object*, void* fn, void* context, Meta, void*, SELF Object** self) {
    auto n = node(self);
    return cancellable(n ? n->subscribe([f = Closure(fn, context)](const void* v) { f.call(v); }) : std::make_shared<Subscription>());
}

// ---- cancellables ----
SWIFT_FN("_$s7Combine14AnyCancellableCMa", Data, uintptr_t) { return {reinterpret_cast<uint64_t>(cancellable_type()), 0}; }
SWIFT_FN("_$s7Combine14AnyCancellableC5store2inyShyACGz_tF", void, uintptr_t* set, SELF Object* self) {
    static auto type = runtime<SWIFTCC Data (*)(uintptr_t, Meta, void*)>("_$sShMa");
    static auto insert = runtime<SWIFTCC bool (*)(void*, void*, Meta, SELF uintptr_t*)>("_$sSh6insertySb8inserted_x17memberAfterInserttxnF");
    static auto witnesses = runtime<void* (*)(void*, Meta, void*)>("_swift_getWitnessTable");
    static void* hashable = witnesses(resolve_symbol("_$s7Combine14AnyCancellableCSHAAMc"), cancellable_type(), nullptr);
    static const Meta self_type = reinterpret_cast<Meta>(type(0, cancellable_type(), hashable).w0);
    Object *value = self, *member = nullptr;
    retain_ref()(self);
    insert(&member, &value, self_type, set);
    release_ref()(member);
}
SWIFT_FN("_$s7Combine14AnyCancellableCSQAAMc#1", bool, Object** a, Object** b) { return *a == *b; }
SWIFT_FN("_$s7Combine14AnyCancellableCSHAAMc#2", long, Meta, void*, SELF Object** s) { return reinterpret_cast<long>(*s) >> 4; }
SWIFT_FN("_$s7Combine14AnyCancellableCSHAAMc#3", void, void* hasher, Meta, void*, SELF Object** s) {
    static auto combine = runtime<SWIFTCC void (*)(unsigned long, SELF void*)>("_$ss6HasherV8_combineyySuF");
    combine(reinterpret_cast<unsigned long>(*s), hasher);
}
SWIFT_FN("_$s7Combine14AnyCancellableCSHAAMc#4", long, long seed, Meta, void*, SELF Object** s) {
    static auto mix = runtime<SWIFTCC long (*)(long, unsigned long)>("_$ss6HasherV5_hash4seed_S2i_SutFZ");
    return mix(seed, reinterpret_cast<unsigned long>(*s));
}
SWIFT_FN("_$s7Combine11CancellableP6cancelyyFTj", void, Meta, void*, SELF Object** self) { cancel(*self); }

// ---- Timer and NotificationCenter publishers ----
struct TimerNode : Subject {
    double interval = 1;
    uint64_t timer = 0;
    void start() {
        if (timer) return;
        timer = timer_add(interval, interval, [this] {
            timespec t;
            clock_gettime(CLOCK_REALTIME, &t);
            const double now = static_cast<double>(t.tv_sec) + t.tv_nsec * 1e-9 - 978307200.0;
            send(&now);
        });
    }
    ~TimerNode() override { if (timer) timer_remove(timer); }
};
SWIFT_FN("_$sSo7NSTimerC10FoundationE7publish5every9tolerance2on2in7optionsAbCE14TimerPublisherCSd_SdSgSo9NSRunLoopCSo0kL4ModeaAnCE16SchedulerOptionsVSgtFZ", Object*, double every) {
    auto n = std::make_shared<TimerNode>();
    n->interval = std::max(every, 0.0001);
    return wrap(n);
}
SWIFT_FN("_$s7Combine20ConnectablePublisherPAAE11autoconnectAA10PublishersO11AutoconnectCy_xGyF", Object*, Meta, void*, SELF Object** self) {
    return make_operator([up = node(self)](Receive r) {
        Token t = up->subscribe(std::move(r));
        if (auto* timer = dynamic_cast<TimerNode*>(up.get())) timer->start();
        t->cancel = [up] {};
        return t;
    });
}
SWIFT_FN("_$sSo20NSNotificationCenterC10FoundationE9publisher3for6objectAbCE9PublisherVSo0A4Namea_yXlSgtF", void, OUT Object** out, id name, id object, SELF id center) {
    static const Class observer = def_class("_CombineNotificationObserver", "NSObject");
    retain(name);
    *out = make_operator([=](Receive r) {
        auto keep = std::make_shared<std::function<void(id)>>([r](id note) { r(&note); });
        id o = alloc(observer);
        static std::mutex mu;
        static std::unordered_map<id, std::shared_ptr<std::function<void(id)>>> handlers;
        static bool installed = false;
        {
            std::lock_guard<std::mutex> l(mu);
            handlers[o] = keep;
            if (!installed) {
                installed = true;
                def(observer, "deliver:", +[](id self, SEL, id note) {
                    std::shared_ptr<std::function<void(id)>> h;
                    { std::lock_guard<std::mutex> l(mu); auto it = handlers.find(self); if (it != handlers.end()) h = it->second; }
                    if (h) (*h)(note);
                });
            }
        }
        send<void>(center, "addObserver:selector:name:object:", o, sel("deliver:"), name, object);
        auto t = std::make_shared<Subscription>();
        t->cancel = [=] {
            send<void>(center, "removeObserver:", o);
            std::lock_guard<std::mutex> l(mu);
            handlers.erase(o);
        };
        return t;
    });
}

// ---- Dispatch ----
// DispatchTime is mach time in nanoseconds; queue.SchedulerTimeType.Stride is carried as seconds.
template <class F> static F c_symbol(const char* name) { return reinterpret_cast<F>(resolve_symbol(name)); }
static uint64_t time_after(uint64_t from, double seconds) {
    if (from == ~0ull || seconds >= 9.2e9) return ~0ull;
    const double d = seconds * 1e9;
    return d < 0 && -d > static_cast<double>(from) ? 1 : from + static_cast<int64_t>(d);
}
static uint64_t dispatch_now() { static auto f = c_symbol<uint64_t (*)(uint64_t, int64_t)>("_dispatch_time"); return f(0, 0); }
SWIFT_FN("_$s8Dispatch0A4TimeV3nowACyFZ", void, OUT uint64_t* r) { *r = dispatch_now(); }
SWIFT_FN("_$s8Dispatch1poiyAA0A4TimeVAD_SdtF", void, OUT uint64_t* r, const uint64_t* t, double s) { *r = time_after(*t, s); }
struct Interval { int64_t value; uint64_t pad[3]; uint32_t unit, none; };
// Cases are numbered in the order the app binds them, so ask the tags themselves.
static double interval_seconds(const Interval* i) {
    static auto tag = [](const char* n) { return *static_cast<const uint32_t*>(resolve_symbol(n)); };
    static const uint32_t s = tag("_$s8Dispatch0A12TimeIntervalO7secondsyACSicACmFWC"), ms = tag("_$s8Dispatch0A12TimeIntervalO12millisecondsyACSicACmFWC"),
                          us = tag("_$s8Dispatch0A12TimeIntervalO12microsecondsyACSicACmFWC"), ns = tag("_$s8Dispatch0A12TimeIntervalO11nanosecondsyACSicACmFWC");
    const double v = static_cast<double>(i->value);
    return i->unit == s ? v : i->unit == ms ? v * 1e-3 : i->unit == us ? v * 1e-6 : i->unit == ns ? v * 1e-9 : 1e10;
}
SWIFT_FN("_$s8Dispatch1poiyAA0A4TimeVAD_AA0aB8IntervalOtF", void, OUT uint64_t* r, const uint64_t* t, const Interval* i) { *r = time_after(*t, interval_seconds(i)); }
SWIFT_FN("_$s8Dispatch0A4TimeV8distance2toAA0aB8IntervalOAC_tF", void, OUT Interval* r, const uint64_t* to, SELF const uint64_t* from) {
    *r = Interval{static_cast<int64_t>(*to - *from), {}, *static_cast<const uint32_t*>(resolve_symbol("_$s8Dispatch0A12TimeIntervalO11nanosecondsyACSicACmFWC")), 0};
}
SWIFT_FN("_$s8Dispatch0A12TimeIntervalO2eeoiySbAC_ACtFZ", bool, const Interval* a, const Interval* b) { return interval_seconds(a) == interval_seconds(b); }
SWIFT_FN("_$s8Dispatch0A3QoSV11unspecifiedACvgZ", void, OUT uint64_t* r) { *r = 0; }
SWIFT_FN("_$sSo17OS_dispatch_queueC8DispatchE10AttributesV10concurrentAEvgZ", void, OUT uint64_t* r) { *r = 2; }
SWIFT_FN("_$sSo17OS_dispatch_queueC8DispatchE17SchedulerTimeTypeV6StrideV7secondsyAGSdFZ", void, OUT double* r, double s) { *r = s; }
SWIFT_FN("_$sSo17OS_dispatch_queueC8DispatchE5label3qos10attributes20autoreleaseFrequency6targetABSS_AC0D3QoSVAbCE10AttributesVAbCE011AutoreleaseI0OABSgtcfC", void*, String label, const void*, const uint64_t* attributes) {
    static auto create = c_symbol<void* (*)(const char*, void*)>("_dispatch_queue_create");
    const std::string name = text(label);
    release_string(label);
    static void* concurrent = resolve_symbol("__dispatch_queue_attr_concurrent");
    return create(strdup(name.c_str()), *attributes & 2 ? concurrent : nullptr);
}
SWIFT_FN("_$sSo17OS_dispatch_queueC8DispatchE6global3qosAbC0D3QoSV0G6SClassO_tFZ", void*, const void*) {
    static auto global = c_symbol<void* (*)(long, unsigned long)>("_dispatch_get_global_queue");
    return global(0, 0);
}
SWIFT_FN("_$sSo17OS_dispatch_queueC8DispatchE5async5group3qos5flags7executeySo0a1_b1_F0CSg_AC0D3QoSVAC0D13WorkItemFlagsVyyXBtF", void, void* group, const void*, const void*, id block, SELF void* queue) {
    static auto async = c_symbol<void (*)(void*, id)>("_dispatch_async");
    static auto group_async = c_symbol<void (*)(void*, void*, id)>("_dispatch_group_async");
    if (group) group_async(group, queue, block); else async(queue, block);
}
SWIFT_FN("_$sSo17OS_dispatch_queueC8DispatchE10asyncAfter8deadline3qos5flags7executeyAC0D4TimeV_AC0D3QoSVAC0D13WorkItemFlagsVyyXBtF", void, const uint64_t* when, const void*, const void*, id block, SELF void* queue) {
    static auto after = c_symbol<void (*)(uint64_t, void*, id)>("_dispatch_after");
    after(*when, queue, block);
}
struct WorkItem { Meta isa; uint64_t refs; id block; bool cancelled; };
SWIFT_FN("_$s8Dispatch0A8WorkItemC5flags5blockAcA0abC5FlagsV_yyXBtcfc", WorkItem*, const void*, id block, SELF WorkItem* self) {
    static auto copy = c_symbol<id (*)(id)>("__Block_copy");
    self->block = copy(block);
    self->cancelled = false;
    return self;
}
SWIFT_FN("_$s8Dispatch0A8WorkItemC6cancelyyFTj", void, SELF WorkItem* self) { self->cancelled = true; }
SWIFT_FN("_$sSo17OS_dispatch_queueC8DispatchE10asyncAfter8deadline7executeyAC0D4TimeV_AC0D8WorkItemCtF", void, const uint64_t* when, WorkItem* item, SELF void* queue) {
    static auto after = c_symbol<void (*)(uint64_t, void*, void*, void (*)(void*))>("_dispatch_after_f");
    retain_ref()(item);
    after(*when, queue, item, +[](void* p) {
        auto* w = static_cast<WorkItem*>(p);
        // a block literal's invoke pointer is its third word
        if (!w->cancelled) reinterpret_cast<void (*)(id)>(reinterpret_cast<void**>(w->block)[2])(w->block);
        release_ref()(w);
    });
}

}  // namespace app::swift
