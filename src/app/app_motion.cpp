// View animation: UIView's block and begin/commit forms, and Core Animation objects added to a view's layer. The model
// changes at once, as in UIKit; the compositor asks view_shown() for the value on screen.
#include <algorithm>
#include <cmath>
#include <cstring>

#include "app_animation.hpp"
#include "app_view.hpp"

namespace app {
void* block_invoke_ptr(id block);
id block_copy(id block);
void block_release(id block);

namespace {

using anim::Anim;
using anim::Value;

struct Track { std::shared_ptr<Anim> a; double start; std::string key, name; id animation; long group; };
std::unordered_map<id, std::vector<Track>> g_tracks;       // by view or layer, which stay retained while they have any
uint64_t g_ticker = 0;

struct Context {
    double duration = 0.25, delay = 0;
    anim::Curve curve{0.42f, 0, 0.58f, 1};
    anim::Spring spring;
    bool repeat = false, reverse = false, keyframes = false, off = false;
    long group = 0;
    double frame_base = 0, frame_length = 0;               // the whole keyframe animation's delay and duration
    id delegate = nullptr; SEL did_stop{}; void* info = nullptr; id name = nullptr;
};
std::vector<Context> g_contexts;
long g_group = 0;
bool g_enabled = true;

Value of(std::initializer_list<double> v) { Value r; for (double x : v) r.v[r.n++] = x; return r; }
double length(const Track& t) { return t.a->total(); }

// Lets the run loop draw while something moves, and retires what has ended.
void tick() {
    const double now = now_s();
    std::vector<std::pair<id, Track>> ended;
    for (auto it = g_tracks.begin(); it != g_tracks.end();) {
        auto& all = it->second;
        for (size_t i = 0; i < all.size();) {
            if (now - all[i].start < length(all[i]) || (!all[i].a->removed && all[i].a->fill_forwards)) { ++i; continue; }
            ended.emplace_back(it->first, all[i]);
            all.erase(all.begin() + static_cast<long>(i));
        }
        if (all.empty()) { id owner = it->first; it = g_tracks.erase(it); autorelease(owner); } else ++it;
    }
    if (g_tracks.empty() && g_ticker) { timer_remove(g_ticker); g_ticker = 0; }
    for (auto& [owner, t] : ended) {
        if (!t.animation) continue;
        if (id d = t.a->delegate; d && responds(d, sel("animationDidStop:finished:"))) send<void>(d, "animationDidStop:finished:", t.animation, true);
        autorelease(t.animation);
    }
}
void add(id owner, Track t) {
    auto [it, fresh] = g_tracks.try_emplace(owner);
    if (fresh) retain(owner);
    it->second.push_back(std::move(t));
    if (!g_ticker) g_ticker = timer_add(1.0 / 60, 1.0 / 60, tick);
}

void record(id v, const char* key, const Value& before, const Value& shown, const Value& after) {
    if (!std::memcmp(before.v, after.v, sizeof before.v)) return;
    const Context& c = g_contexts.back();
    if (auto it = g_tracks.find(v); it != g_tracks.end())
        it->second.erase(std::remove_if(it->second.begin(), it->second.end(), [&](const Track& t) { return !t.animation && t.key == key && !(c.keyframes && t.group == c.group); }), it->second.end());
    auto a = std::make_shared<Anim>();
    a->duration = c.duration;
    a->curve = c.curve;
    a->spring = c.spring;
    a->fill_backwards = true;
    a->autoreverses = c.reverse;
    a->repeat = c.repeat ? INFINITY : 0;
    a->from = c.keyframes ? before : shown;
    a->to = after;
    add(v, {a, now_s() + c.delay, key, "", nullptr, c.group});
}
void snapshot(const ViewExt* e, Value out[4]) {
    out[0] = of({e->alpha});
    out[1] = of({e->center.x, e->center.y});
    out[2] = of({e->bounds.size.width, e->bounds.size.height});
    out[3] = of({e->transform.a, e->transform.b, e->transform.c, e->transform.d, e->transform.tx, e->transform.ty});
}
const char* const kKeys[4] = {"alpha", "center", "size", "transform"};

bool moving() { return !g_contexts.empty() && !g_contexts.back().off && g_enabled && g_contexts.back().duration > 0; }

// Sets one sampled value; layer key paths use Core Animation's names.
void apply(Shown& s, const Track& t, double elapsed) {
    const std::string& k = t.key;
    auto take = [&](double* const* parts, int n) {
        Value current;
        for (int i = 0; i < n; ++i) current.v[current.n++] = *parts[i];
        const Value v = t.a->sample(elapsed, current);
        for (int i = 0; i < n && i < v.n; ++i) *parts[i] = t.a->additive ? *parts[i] + v.v[i] : v.v[i];
    };
    CGAffineTransform& m = s.transform;
    double *alpha[] = {&s.alpha}, *at[] = {&s.center.x, &s.center.y}, *size[] = {&s.size.width, &s.size.height}, *all[] = {&m.a, &m.b, &m.c, &m.d, &m.tx, &m.ty};
    if (k == "alpha" || k == "opacity") take(alpha, 1);
    else if (k == "center" || k == "position") take(at, 2);
    else if (k == "position.x") take(at, 1);
    else if (k == "position.y") take(at + 1, 1);
    else if (k == "size" || k == "bounds.size") take(size, 2);
    else if (k == "transform.translation.x") take(all + 4, 1);
    else if (k == "transform.translation.y") take(all + 5, 1);
    else if (k == "transform.scale.x") take(all, 1);
    else if (k == "transform.scale.y") take(all + 3, 1);
    else if (k == "transform.scale") {
        const Value v = t.a->sample(elapsed, of({std::hypot(m.a, m.b)}));
        if (v.n) { m.a = v.v[0]; m.d = v.n > 1 ? v.v[1] : v.v[0]; }
    } else if (k == "transform") {
        const Value v = t.a->sample(elapsed, t.animation ? of({m.a, m.b, 0, 0, m.c, m.d, 0, 0, 0, 0, 1, 0, m.tx, m.ty, 0, 1}) : of({m.a, m.b, m.c, m.d, m.tx, m.ty}));
        if (v.n == 16) m = {v.v[0], v.v[1], v.v[4], v.v[5], v.v[12], v.v[13]};
        else if (v.n == 6) m = {v.v[0], v.v[1], v.v[2], v.v[3], v.v[4], v.v[5]};
    }
}
void apply_all(Shown& s, id owner) {
    auto it = g_tracks.find(owner);
    if (it == g_tracks.end()) return;
    const double now = now_s();
    std::vector<std::string> set;
    for (const Track& t : it->second) {
        const double at = now - t.start;
        if (at >= length(t) && !t.a->fill_forwards) continue;
        if (at < 0 && (!t.a->fill_backwards || std::find(set.begin(), set.end(), t.key) != set.end())) continue;
        apply(s, t, std::max(0.0, at));
        set.push_back(t.key);
    }
}

void call(id block) { if (block) reinterpret_cast<void (*)(id)>(block_invoke_ptr(block))(block); }
void finish(id completion, double after) {
    if (!completion) return;
    id c = block_copy(completion);
    timer_add(after, 0, [c] { reinterpret_cast<void (*)(id, bool)>(block_invoke_ptr(c))(c, true); block_release(c); });
}
Context context(double duration, double delay, NSUInteger options) {
    static const anim::Curve curves[4] = {{0.42f, 0, 0.58f, 1}, {0.42f, 0, 1, 1}, {0, 0, 0.58f, 1}, {0, 0, 1, 1}};
    Context c;
    c.duration = duration; c.delay = delay;
    c.curve = curves[(options >> 16) & 3];
    c.repeat = options & 8; c.reverse = options & 16;
    c.group = ++g_group;
    return c;
}
void run(const Context& c, id block, id completion) {
    g_contexts.push_back(c);
    call(block);
    g_contexts.pop_back();
    if (!c.repeat) finish(completion, g_enabled ? c.delay + c.duration * (c.reverse ? 2 : 1) : 0);
}

}  // namespace

Shown view_shown(id v, const ViewExt* e) {
    Shown s{e->alpha, e->center, e->bounds.size, e->transform};
    if (g_tracks.empty()) return s;
    apply_all(s, v);
    if (e->layer) apply_all(s, e->layer);
    return s;
}

Change::Change(id view) : v(moving() ? view : nullptr) {
    const ViewExt* e = v ? view_find(v) : nullptr;
    if (!e) { v = nullptr; return; }
    Value now[4];
    snapshot(e, now);
    for (int i = 0; i < 4; ++i) std::memcpy(before[i], now[i].v, sizeof before[i]);
}
Change::~Change() {
    const ViewExt* e = v ? view_find(v) : nullptr;
    if (!e) return;
    Value after[4], was[4], seen[4];
    snapshot(e, after);
    for (int i = 0; i < 4; ++i) { was[i] = after[i]; std::memcpy(was[i].v, before[i], sizeof before[i]); }
    Shown s{before[0][0], {before[1][0], before[1][1]}, {before[2][0], before[2][1]}, {before[3][0], before[3][1], before[3][2], before[3][3], before[3][4], before[3][5]}};
    apply_all(s, v);
    seen[0] = of({s.alpha}); seen[1] = of({s.center.x, s.center.y}); seen[2] = of({s.size.width, s.size.height});
    seen[3] = of({s.transform.a, s.transform.b, s.transform.c, s.transform.d, s.transform.tx, s.transform.ty});
    for (int i = 0; i < 4; ++i) record(v, kKeys[i], was[i], seen[i], after[i]);
}

void layer_animate(id layer, id animation, id key) {
    auto a = anim::of(animation);
    if (!layer || !a) return;
    const std::string name = key ? utf8(key) : "";
    if (!name.empty()) layer_stop(layer, key);
    auto copy = std::make_shared<Anim>(*a);
    const double start = a->begin > 0 ? a->begin : now_s();
    std::vector<std::shared_ptr<Anim>> parts = copy->children;
    if (parts.empty()) { add(layer, {copy, start, copy->key_path, name, retain(animation), 0}); return; }
    for (auto& p : parts) {
        if (p->duration <= 0) p->duration = copy->duration;
        p->removed = copy->removed; p->fill_forwards |= copy->fill_forwards; p->fill_backwards |= copy->fill_backwards;
        add(layer, {p, start + p->begin, p->key_path, name, nullptr, 0});
    }
    add(layer, {copy, start, "", name, retain(animation), 0});    // carries the delegate to the group's end
}
void layer_stop(id layer, id key) {
    auto it = g_tracks.find(layer);
    if (it == g_tracks.end()) return;
    const std::string name = key ? utf8(key) : "";
    auto& all = it->second;
    for (size_t i = 0; i < all.size();) {
        if (key && all[i].name != name) { ++i; continue; }
        if (all[i].animation) autorelease(all[i].animation);
        all.erase(all.begin() + static_cast<long>(i));
    }
    if (all.empty()) { g_tracks.erase(it); autorelease(layer); }
}
id layer_animation(id layer, id key) {
    auto it = g_tracks.find(layer);
    if (it != g_tracks.end() && key) for (auto& t : it->second) if (t.animation && t.name == utf8(key)) return t.animation;
    return nullptr;
}

void init_motion() {
    Class V = class_named("UIView");
    defc(V, "areAnimationsEnabled", +[](id, SEL) -> bool { return g_enabled; });
    defc(V, "_isInAnimationBlock", +[](id, SEL) -> bool { return moving(); });
    defc(V, "setAnimationsEnabled:", +[](id, SEL, bool b) { g_enabled = b; });
    defc(V, "inheritedAnimationDuration", +[](id, SEL) -> double { return moving() ? g_contexts.back().duration : 0; });
    defc(V, "performWithoutAnimation:", +[](id, SEL, id b) { Context c; c.off = true; g_contexts.push_back(c); call(b); g_contexts.pop_back(); });
    defc(V, "animateWithDuration:animations:", +[](id, SEL, double d, id b) { run(context(d, 0, 0), b, nullptr); });
    defc(V, "animateWithDuration:animations:completion:", +[](id, SEL, double d, id b, id done) { run(context(d, 0, 0), b, done); });
    defc(V, "animateWithDuration:delay:options:animations:completion:", +[](id, SEL, double d, double delay, NSUInteger o, id b, id done) { run(context(d, delay, o), b, done); });
    defc(V, "animateWithDuration:delay:usingSpringWithDamping:initialSpringVelocity:options:animations:completion:", +[](id, SEL, double d, double delay, double damping, double velocity, NSUInteger o, id b, id done) {
        Context c = context(d, delay, o);
        const double z = std::min(1.0, std::max(0.05, damping)), w = d > 0 ? 6.9 / (z * d) : 1;   // settled to 0.1% at the end
        c.spring.on = true; c.spring.mass = 1; c.spring.stiffness = w * w; c.spring.damping = 2 * z * w; c.spring.velocity = velocity;
        run(c, b, done);
    });
    defc(V, "animateKeyframesWithDuration:delay:options:animations:completion:", +[](id, SEL, double d, double delay, NSUInteger o, id b, id done) {
        Context c = context(d, delay, o);
        c.curve = anim::Curve();
        c.keyframes = true; c.frame_base = delay; c.frame_length = d;
        run(c, b, done);
    });
    defc(V, "addKeyframeWithRelativeStartTime:relativeDuration:animations:", +[](id, SEL, double at, double part, id b) {
        if (g_contexts.empty() || !g_contexts.back().keyframes) { call(b); return; }
        Context c = g_contexts.back();
        c.delay = c.frame_base + at * c.frame_length;
        c.duration = std::max(1e-3, part * c.frame_length);
        g_contexts.push_back(c);
        call(b);
        g_contexts.pop_back();
    });
    defc(V, "transitionWithView:duration:options:animations:completion:", +[](id, SEL, id, double d, NSUInteger o, id b, id done) { run(context(d, 0, o), b, done); });
    defc(V, "transitionFromView:toView:duration:options:completion:", +[](id, SEL, id from, id to, double d, NSUInteger o, id done) {
        if (o & (1u << 8)) { send<void>(from, "setHidden:", true); send<void>(to, "setHidden:", false); }
        else if (id parent = send(from, "superview")) { send<void>(parent, "addSubview:", to); send<void>(from, "removeFromSuperview"); }
        finish(done, d);
    });

    defc(V, "beginAnimations:context:", +[](id, SEL, id name, void* info) { Context c = context(0.2, 0, 0); c.name = retain(name); c.info = info; g_contexts.push_back(c); });
    defc(V, "setAnimationDuration:", +[](id, SEL, double d) { if (!g_contexts.empty()) g_contexts.back().duration = d; });
    defc(V, "setAnimationDelay:", +[](id, SEL, double d) { if (!g_contexts.empty()) g_contexts.back().delay = d; });
    defc(V, "setAnimationCurve:", +[](id, SEL, long c) { if (!g_contexts.empty()) g_contexts.back().curve = context(0, 0, static_cast<NSUInteger>(c & 3) << 16).curve; });
    defc(V, "setAnimationRepeatCount:", +[](id, SEL, float n) { if (!g_contexts.empty()) g_contexts.back().repeat = n > 1000; });
    defc(V, "setAnimationRepeatAutoreverses:", +[](id, SEL, bool b) { if (!g_contexts.empty()) g_contexts.back().reverse = b; });
    defc(V, "setAnimationDelegate:", +[](id, SEL, id d) { if (!g_contexts.empty()) g_contexts.back().delegate = d; });
    defc(V, "setAnimationDidStopSelector:", +[](id, SEL, SEL s) { if (!g_contexts.empty()) g_contexts.back().did_stop = s; });
    defc(V, "commitAnimations", +[](id, SEL) {
        if (g_contexts.empty()) return;
        const Context c = g_contexts.back();
        g_contexts.pop_back();
        if (!c.delegate || !c.did_stop || c.repeat) { release(c.name); return; }
        retain(c.delegate);
        timer_add(c.delay + c.duration, 0, [c] {
            if (responds(c.delegate, c.did_stop)) send<void>(c.delegate, c.did_stop, c.name, num_b(true), c.info);
            release(c.delegate); release(c.name);
        });
    });
}

}  // namespace app
