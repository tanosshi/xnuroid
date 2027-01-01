// Core Animation's timing model, shared by CALayer-style animations and SceneKit (app_animation.cpp).
#pragma once
#include <memory>

#include "app.hpp"

namespace app::anim {

// An animatable value: a number, point, vector, quaternion, matrix or colour, or an object that switches at the half.
struct Value {
    int n = 0;                       // components; 0 = none
    double v[16] = {};
    bool color = false;
    id object = nullptr;             // borrowed from the animation that owns it
};
Value value_of(id o);                // NSNumber, NSValue or UIColor
Value lerp(const Value& a, const Value& b, double t);

struct Curve {
    float x1 = 0, y1 = 0, x2 = 1, y2 = 1;   // linear
    double at(double t) const;
};

struct Spring { bool on = false; double mass = 1, stiffness = 100, damping = 10, velocity = 0; };

struct Anim {
    std::string key_path, target;    // target: the node a baked channel belongs to ("" = the animated object)
    double begin = 0, duration = 0, speed = 1, offset = 0, repeat = 0, repeat_duration = 0;
    double blend_in = 0, blend_out = 0;
    bool autoreverses = false, removed = true, additive = false, fill_forwards = false, fill_backwards = false;
    Value from, to, by;
    std::vector<Value> values;
    std::vector<double> times;
    bool discrete = false;
    Curve curve;
    std::vector<Curve> curves;
    Spring spring;
    std::vector<std::shared_ptr<Anim>> children;
    std::vector<id> held;            // retained objects the values refer to
    id delegate = nullptr, did_start = nullptr, did_stop = nullptr;   // did_start/did_stop: blocks
    Anim() = default;
    Anim(const Anim&);
    Anim& operator=(const Anim&) = delete;
    ~Anim();
    void hold(id o) { if (o) held.push_back(retain(o)); }
    double total() const;            // seconds from start to end, after speed; infinite when it repeats forever
    // The value `elapsed` seconds after the animation began. `current` stands in for a missing end point.
    Value sample(double elapsed, const Value& current) const;
};
double settling_time(const Spring& s);

struct AnimExt : Ext { std::shared_ptr<Anim> a = std::make_shared<Anim>(); };
std::shared_ptr<Anim> of(id animation);   // null for other objects

void define_classes();               // CAAnimation and its subclasses, CAMediaTimingFunction

}  // namespace app::anim
