// CAAnimation, its subclasses and CAMediaTimingFunction: the objects an app configures, and the evaluation of a
// configured animation at a point in time.
#include "app_animation.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace app {
bool color_components(id c, double rgba[4]);   // app_uikit.cpp
id block_copy(id b);
void block_release(id b);
}

namespace app::anim {

Value value_of(id o) {
    Value r;
    if (!o) return r;
    if (is_number(o)) { r.n = 1; r.v[0] = num_dval(o); return r; }
    static const Class value = class_named("NSValue");
    if (is_kind(o, value)) {
        const std::string t = send<const char*>(o, "objCType");
        alignas(16) uint8_t raw[256] = {};
        if (t.size() > 200) return r;
        send<void>(o, "getValue:", static_cast<void*>(raw));
        const size_t eq = t.find('=');
        const std::string fields = eq == std::string::npos ? t : t.substr(eq + 1);
        const long f = std::count(fields.begin(), fields.end(), 'f'), d = std::count(fields.begin(), fields.end(), 'd');
        const bool rect = t.find("Rect") != std::string::npos;
        r.n = static_cast<int>(std::min(16L, rect ? 4L : std::max(f, d)));
        for (int i = 0; i < r.n; ++i) r.v[i] = f >= d && !rect ? reinterpret_cast<float*>(raw)[i] : reinterpret_cast<double*>(raw)[i];
        return r;
    }
    double c[4];
    if (color_components(o, c)) { r.n = 4; r.color = true; std::copy(c, c + 4, r.v); return r; }
    r.object = o;
    return r;
}

Value lerp(const Value& a, const Value& b, double t) {
    if (a.object || b.object || a.n != b.n) return t < 0.5 && (a.n || a.object) ? a : b;
    Value r = a;
    for (int i = 0; i < a.n; ++i) r.v[i] = a.v[i] + (b.v[i] - a.v[i]) * t;
    return r;
}

double Curve::at(double t) const {
    if (t <= 0) return 0;
    if (t >= 1) return 1;
    if (x1 == y1 && x2 == y2) return t;
    auto bezier = [](double p1, double p2, double s) { return ((1 - 3 * p2 + 3 * p1) * s + (3 * p2 - 6 * p1)) * s * s + 3 * p1 * s; };
    double lo = 0, hi = 1, s = t;
    for (int i = 0; i < 24; ++i) {
        const double x = bezier(x1, x2, s);
        if (std::fabs(x - t) < 1e-6) break;
        (x < t ? lo : hi) = s;
        s = (lo + hi) / 2;
    }
    return bezier(y1, y2, s);
}

static double spring_at(const Spring& s, double t) {
    const double w0 = std::sqrt(s.stiffness / s.mass), zeta = s.damping / (2 * std::sqrt(s.stiffness * s.mass));
    if (zeta < 1) {
        const double wd = w0 * std::sqrt(1 - zeta * zeta);
        return 1 - std::exp(-zeta * w0 * t) * (std::cos(wd * t) + (zeta * w0 - s.velocity) / wd * std::sin(wd * t));
    }
    return 1 - std::exp(-w0 * t) * (1 + (w0 - s.velocity) * t);
}
double settling_time(const Spring& s) {
    const double w0 = std::sqrt(s.stiffness / s.mass), zeta = std::min(1.0, s.damping / (2 * std::sqrt(s.stiffness * s.mass)));
    return zeta * w0 > 0 ? std::log(1000.0) / (zeta * w0) : 60;
}

Anim::Anim(const Anim& o)
    : key_path(o.key_path), target(o.target), begin(o.begin), duration(o.duration), speed(o.speed), offset(o.offset), repeat(o.repeat),
      repeat_duration(o.repeat_duration), blend_in(o.blend_in), blend_out(o.blend_out), autoreverses(o.autoreverses), removed(o.removed),
      additive(o.additive), fill_forwards(o.fill_forwards), fill_backwards(o.fill_backwards), from(o.from), to(o.to), by(o.by), values(o.values),
      times(o.times), discrete(o.discrete), curve(o.curve), curves(o.curves), spring(o.spring), held(o.held), delegate(retain(o.delegate)),
      did_start(o.did_start ? block_copy(o.did_start) : nullptr), did_stop(o.did_stop ? block_copy(o.did_stop) : nullptr) {
    for (id h : held) retain(h);
    for (auto& c : o.children) children.push_back(std::make_shared<Anim>(*c));
}
Anim::~Anim() {
    for (id h : held) release(h);
    release(delegate);
    if (did_start) block_release(did_start);
    if (did_stop) block_release(did_stop);
}

double Anim::total() const {
    const double rate = speed > 0 ? speed : 1, cycle = duration * (autoreverses ? 2 : 1);
    if (repeat_duration > 0) return repeat_duration / rate;
    return cycle * (repeat > 0 ? repeat : 1) / rate;
}

Value Anim::sample(double elapsed, const Value& current) const {
    double local = elapsed * speed + offset;
    const double cycle = duration * (autoreverses ? 2 : 1);
    if (elapsed >= total()) {
        local = duration;
        const double turns = repeat > 0 ? repeat : 1;
        if (std::isfinite(turns) && turns != std::floor(turns)) local = duration * (turns - std::floor(turns));
        if (autoreverses) local = 0;
    } else if (cycle > 0) {
        local = std::fmod(std::max(0.0, local), cycle);
        if (local > duration) local = cycle - local;
    }
    const double t = duration > 0 ? std::min(1.0, std::max(0.0, local / duration)) : 1;
    if (!values.empty()) {
        const size_t n = values.size();
        const double p = curve.at(t);
        if (n == 1) return values[0];
        size_t i = 0;
        double a = 0, b = 1;
        if (times.size() == n) {
            while (i + 2 < n && p >= times[i + 1]) ++i;
            a = times[i], b = times[i + 1];
        } else {
            i = std::min(n - 2, static_cast<size_t>(p * (n - 1)));
            a = double(i) / (n - 1), b = double(i + 1) / (n - 1);
        }
        double u = b > a ? std::min(1.0, std::max(0.0, (p - a) / (b - a))) : 1;
        if (i < curves.size()) u = curves[i].at(u);
        return discrete ? values[u >= 1 ? i + 1 : i] : lerp(values[i], values[i + 1], u);
    }
    auto present = [](const Value& v) { return v.n || v.object; };
    auto add = [](Value a, const Value& b, double sign) { for (int i = 0; i < a.n && i < b.n; ++i) a.v[i] += sign * b.v[i]; return a; };
    Value f = from, g = to;
    if (!present(f)) f = present(g) && present(by) ? add(g, by, -1) : current;
    if (!present(g)) g = present(by) ? add(f, by, 1) : current;
    return lerp(f, g, spring.on ? spring_at(spring, local) : curve.at(t));
}

std::shared_ptr<Anim> of(id o) { AnimExt* e = ext_as<AnimExt>(o); return e ? e->a : nullptr; }

namespace {
Anim& ax(id o) { return *ext_get<AnimExt>(o)->a; }
struct CurveExt : Ext { Curve c; };
Curve curve_of(id f) { CurveExt* e = ext_as<CurveExt>(f); return e ? e->c : Curve(); }
id make_curve(Class c, Curve v) { id o = alloc(c); ext_get<CurveExt>(o)->c = v; return autorelease(o); }
id object_of(Anim& a, const Value& v) {
    if (v.object) return v.object;
    for (id h : a.held) { const Value w = value_of(h); if (w.n == v.n && !std::memcmp(w.v, v.v, sizeof v.v)) return h; }
    return nullptr;
}
}  // namespace

#define NUMBER(CLS, GET, SET, TYPE, FIELD)                                            \
    def(CLS, GET, +[](id self, SEL) -> TYPE { return static_cast<TYPE>(ax(self).FIELD); }); \
    def(CLS, SET, +[](id self, SEL, TYPE v) { ax(self).FIELD = v; })
#define VALUE(GET, SET, FIELD)                                                        \
    def(BA, GET, +[](id self, SEL) -> id { return object_of(ax(self), ax(self).FIELD); });  \
    def(BA, SET, +[](id self, SEL, id v) { ax(self).hold(v); ax(self).FIELD = value_of(v); })

void define_classes() {
    Class AN = def_class("CAAnimation", "NSObject");
    defc(AN, "animation", +[](id self, SEL) -> id { id o = alloc(reinterpret_cast<Class>(self)); return autorelease(send(o, "init")); });
    def(AN, "init", +[](id self, SEL) -> id {
        Anim& a = ax(self);
        a.spring.on = is_kind(self, "CASpringAnimation");
        if (!a.spring.on && is_kind(self, "CABasicAnimation")) a.duration = 0.25;
        return self;
    });
    auto copy = +[](id self, SEL) -> id {
        id o = alloc(class_of(self));
        ext_get<AnimExt>(o)->a = std::make_shared<Anim>(ax(self));
        return o;
    };
    def(AN, "copy", copy);
    def(AN, "copyWithZone:", +[](id self, SEL, void*) -> id { return send(self, "copy"); });
    NUMBER(AN, "duration", "setDuration:", double, duration);
    NUMBER(AN, "beginTime", "setBeginTime:", double, begin);
    NUMBER(AN, "timeOffset", "setTimeOffset:", double, offset);
    NUMBER(AN, "repeatCount", "setRepeatCount:", float, repeat);
    NUMBER(AN, "repeatDuration", "setRepeatDuration:", double, repeat_duration);
    NUMBER(AN, "speed", "setSpeed:", float, speed);
    NUMBER(AN, "autoreverses", "setAutoreverses:", bool, autoreverses);
    NUMBER(AN, "isRemovedOnCompletion", "setRemovedOnCompletion:", bool, removed);
    NUMBER(AN, "isAdditive", "setAdditive:", bool, additive);
    NUMBER(AN, "fadeInDuration", "setFadeInDuration:", double, blend_in);
    NUMBER(AN, "fadeOutDuration", "setFadeOutDuration:", double, blend_out);
    def(AN, "setCumulative:", +[](id, SEL, bool) {});
    def(AN, "setFillMode:", +[](id self, SEL, id mode) {
        const std::string m = utf8(mode);
        ax(self).fill_forwards = m.find("orwards") != std::string::npos || m.find("oth") != std::string::npos;
        ax(self).fill_backwards = m.find("ackwards") != std::string::npos || m.find("oth") != std::string::npos;
    });
    def(AN, "fillMode", +[](id self, SEL) -> id {
        const Anim& a = ax(self);
        return str(a.fill_forwards ? a.fill_backwards ? "both" : "forwards" : a.fill_backwards ? "backwards" : "removed");
    });
    def(AN, "setTimingFunction:", +[](id self, SEL, id f) { ax(self).curve = curve_of(f); });
    def(AN, "timingFunction", +[](id self, SEL) -> id { return make_curve(class_named("CAMediaTimingFunction"), ax(self).curve); });
    def(AN, "setDelegate:", +[](id self, SEL, id d) { Anim& a = ax(self); retain(d); release(a.delegate); a.delegate = d; });
    def(AN, "delegate", +[](id self, SEL) -> id { return ax(self).delegate; });

    Class PA = def_class("CAPropertyAnimation", "CAAnimation");
    defc(PA, "animationWithKeyPath:", +[](id self, SEL, id path) -> id {
        id o = send(alloc(reinterpret_cast<Class>(self)), "init");
        ax(o).key_path = utf8(path);
        return autorelease(o);
    });
    def(PA, "initWithKeyPath:", +[](id self, SEL, id path) -> id { self = send(self, "init"); ax(self).key_path = utf8(path); return self; });
    def(PA, "keyPath", +[](id self, SEL) -> id { return str(ax(self).key_path); });
    def(PA, "setKeyPath:", +[](id self, SEL, id path) { ax(self).key_path = utf8(path); });
    def(PA, "setValueFunction:", +[](id, SEL, id) {});

    Class BA = def_class("CABasicAnimation", "CAPropertyAnimation");
    VALUE("fromValue", "setFromValue:", from);
    VALUE("toValue", "setToValue:", to);
    VALUE("byValue", "setByValue:", by);

    Class SA = def_class("CASpringAnimation", "CABasicAnimation");
    NUMBER(SA, "mass", "setMass:", double, spring.mass);
    NUMBER(SA, "stiffness", "setStiffness:", double, spring.stiffness);
    NUMBER(SA, "damping", "setDamping:", double, spring.damping);
    NUMBER(SA, "initialVelocity", "setInitialVelocity:", double, spring.velocity);
    def(SA, "settlingDuration", +[](id self, SEL) -> double { return settling_time(ax(self).spring); });

    Class KA = def_class("CAKeyframeAnimation", "CAPropertyAnimation");
    def(KA, "setValues:", +[](id self, SEL, id v) {
        Anim& a = ax(self);
        a.hold(v);
        a.values.clear();
        if (v) for (id o : arr_items(v)) a.values.push_back(value_of(o));
    });
    def(KA, "setKeyTimes:", +[](id self, SEL, id v) {
        Anim& a = ax(self);
        a.times.clear();
        if (v) for (id o : arr_items(v)) a.times.push_back(num_dval(o));
    });
    def(KA, "setTimingFunctions:", +[](id self, SEL, id v) {
        Anim& a = ax(self);
        a.curves.clear();
        if (v) for (id o : arr_items(v)) a.curves.push_back(curve_of(o));
    });
    def(KA, "setCalculationMode:", +[](id self, SEL, id m) { ax(self).discrete = utf8(m) == "discrete"; });
    def(KA, "setPath:", +[](id, SEL, id) {});

    Class GR = def_class("CAAnimationGroup", "CAAnimation");
    def(GR, "setAnimations:", +[](id self, SEL, id v) {
        Anim& a = ax(self);
        a.children.clear();
        if (v) for (id o : arr_items(v)) if (auto c = of(o)) a.children.push_back(std::make_shared<Anim>(*c));
    });
    Class TR = def_class("CATransition", "CAAnimation");
    def(TR, "setType:", +[](id, SEL, id) {});
    def(TR, "setSubtype:", +[](id, SEL, id) {});

    Class TF = def_class("CAMediaTimingFunction", "NSObject");
    defc(TF, "functionWithName:", +[](id self, SEL, id name) -> id {
        const std::string n = utf8(name);
        Curve c;
        if (n.find("aseInEaseOut") != std::string::npos) c = {0.42f, 0, 0.58f, 1};
        else if (n.find("aseIn") != std::string::npos) c = {0.42f, 0, 1, 1};
        else if (n.find("aseOut") != std::string::npos) c = {0, 0, 0.58f, 1};
        else if (n.find("efault") != std::string::npos) c = {0.25f, 0.1f, 0.25f, 1};
        return make_curve(reinterpret_cast<Class>(self), c);
    });
    defc(TF, "functionWithControlPoints::::", +[](id self, SEL, float a, float b, float c, float d) -> id { return make_curve(reinterpret_cast<Class>(self), {a, b, c, d}); });
    def(TF, "initWithControlPoints::::", +[](id self, SEL, float a, float b, float c, float d) -> id { ext_get<CurveExt>(self)->c = {a, b, c, d}; return self; });
}

}  // namespace app::anim
