// CoreGraphics, UIGraphics and CoreText functions called by 32-bit guest code. The native implementations are the ones
// the arm64 path uses; their C++ signatures say how the guest passed the arguments and wants the result.
#include "app_text.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <string>
#include <unordered_map>

namespace app::armv7 {
namespace {

using Functions = std::unordered_map<std::string, std::function<void(uint32_t*)>>;

template <class R, class... A, size_t... I>
void invoke(R (*fn)(A...), const uint32_t* words, uint32_t* r, std::index_sequence<I...>) {
    constexpr SEL none = "";
    std::tuple<Argument<A>...> args;
    Reader reader{words, none, 0};
    (std::get<I>(args).read(reader), ...);
    if constexpr (std::is_void_v<R>) {
        fn(std::get<I>(args).get()...);
    } else {
        const R v = fn(std::get<I>(args).get()...);
        uint32_t* const out = Value<R>::aggregate ? reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(r[0])) : r;
        Value<R>::write(out, v, none, -1);
    }
    (std::get<I>(args).finish(none), ...);
}

template <class R, class... A> void call(R (*fn)(A...), uint32_t* r) {
    constexpr int count = (Argument<A>::words + ... + 0);
    int first = 0;
    if constexpr (!std::is_void_v<R>) first = Value<R>::aggregate;
    uint32_t words[count + 1] = {};
    const auto* stack = reinterpret_cast<const uint32_t*>(static_cast<uintptr_t>(r[13]));
    for (int i = 0; i < count; ++i) words[i] = first + i < 4 ? r[first + i] : stack[first + i - 4];
    invoke(fn, words, r, std::index_sequence_for<A...>());
}

template <class R, class... A> void add(Functions& f, const char* name, R (*fn)(A...)) {
    f[name] = [fn](uint32_t* r) { call(fn, r); };
}
// The implementation registered for arm64 code under the same name.
template <class F> void share(Functions& f, std::initializer_list<const char*> names) {
    for (const char* name : names) if (auto* fn = reinterpret_cast<F*>(resolve_symbol(name))) add(f, name, fn);
}

CGRect standard(CGRect r) {
    if (r.size.width < 0) { r.origin.x += r.size.width; r.size.width = -r.size.width; }
    if (r.size.height < 0) { r.origin.y += r.size.height; r.size.height = -r.size.height; }
    return r;
}
bool is_null(const CGRect& r) { return std::isinf(r.origin.x) || std::isinf(r.origin.y); }
bool same(const CGRect& a, const CGRect& b) {
    return a.origin.x == b.origin.x && a.origin.y == b.origin.y && a.size.width == b.size.width && a.size.height == b.size.height;
}
CGRect common(CGRect a, CGRect b) {
    a = standard(a);
    b = standard(b);
    const double x = std::max(a.origin.x, b.origin.x), y = std::max(a.origin.y, b.origin.y);
    const double right = std::min(a.origin.x + a.size.width, b.origin.x + b.size.width);
    const double bottom = std::min(a.origin.y + a.size.height, b.origin.y + b.size.height);
    if (is_null(a) || is_null(b) || right < x || bottom < y) return {{INFINITY, INFINITY}, {0, 0}};
    return {{x, y}, {right - x, bottom - y}};
}

CGRect glyph_rects(id font, uint32_t, const uint16_t* glyphs, float* rects, uint32_t count) {
    double left = INFINITY, bottom = INFINITY, right = -INFINITY, top = -INFINITY;
    for (uint32_t i = 0; i < count; ++i) {
        const CGRect g = glyph_bounds(font, glyphs[i]);
        if (rects) {
            const double v[] = {g.origin.x, g.origin.y, g.size.width, g.size.height};
            std::copy(v, v + 4, rects + 4 * i);
        }
        if (!g.size.width) continue;
        left = std::min(left, g.origin.x);
        bottom = std::min(bottom, g.origin.y);
        right = std::max(right, g.origin.x + g.size.width);
        top = std::max(top, g.origin.y + g.size.height);
    }
    return left == INFINITY ? CGRect{} : CGRect{{left, bottom}, {right - left, top - bottom}};
}

id gradient(id space, const float* components, const float* locations, uint32_t count) {
    using Create = id(void*, const double*, const double*, size_t);
    const std::vector<double> colors(components, components + 4 * count);
    const std::vector<double> stops(locations, locations ? locations + count : locations);
    return reinterpret_cast<Create*>(resolve_symbol("_CGGradientCreateWithColorComponents"))(
        space, colors.data(), locations ? stops.data() : nullptr, count);
}

Functions* functions() {
    auto* f = new Functions();
    share<void(CGSize, bool, double)>(*f, {"_UIGraphicsBeginImageContextWithOptions"});
    share<void()>(*f, {"_UIGraphicsEndImageContext"});
    share<id()>(*f, {"_UIGraphicsGetCurrentContext", "_UIGraphicsGetImageFromCurrentImageContext"});
    add(*f, "_CGColorSpaceCreateDeviceRGB", +[]() -> uint32_t { return 1; });   // the native one is a token too
    share<void(id)>(*f, {"_CGContextSaveGState", "_CGContextRestoreGState", "_CGContextBeginPath", "_CGContextStrokePath", "_CGContextClip"});
    share<void(id, double, double)>(*f, {"_CGContextMoveToPoint", "_CGContextAddLineToPoint"});
    share<void(id, double)>(*f, {"_CGContextSetLineWidth"});
    share<void(id, id)>(*f, {"_CGContextAddPath"});
    share<void(id, CGRect)>(*f, {"_CGContextFillRect"});
    share<void(id, id, CGPoint, CGPoint, uint32_t)>(*f, {"_CGContextDrawLinearGradient"});
    share<void(id, id, CGPoint, double, CGPoint, double, uint32_t)>(*f, {"_CGContextDrawRadialGradient"});
    share<id(CGRect, const void*)>(*f, {"_CGPathCreateWithRect"});
    share<CGAffineTransform(double, double)>(*f, {"_CGAffineTransformMakeScale"});
    share<CGSize(CGSize, CGAffineTransform)>(*f, {"_CGSizeApplyAffineTransform"});
    share<bool(CGRect, CGPoint)>(*f, {"_CGRectContainsPoint"});
    share<void(CGRect, CGRect*, CGRect*, double, uint32_t)>(*f, {"_CGRectDivide"});
    share<double(CGRect)>(*f, {"_CGRectGetMinX", "_CGRectGetMidX", "_CGRectGetMaxX", "_CGRectGetMinY", "_CGRectGetMidY", "_CGRectGetMaxY",
                               "_CGRectGetWidth", "_CGRectGetHeight"});
    share<CGRect(CGRect, double, double)>(*f, {"_CGRectInset", "_CGRectOffset"});
    share<CGRect(CGRect, CGRect)>(*f, {"_CGRectUnion"});
    share<id(uint32_t, double, id)>(*f, {"_CTFontCreateUIFontForLanguage"});
    add(*f, "_CGGradientCreateWithColorComponents", &gradient);
    add(*f, "_CTFontGetBoundingRectsForGlyphs", &glyph_rects);
    add(*f, "_CGRectIntersection", &common);
    add(*f, "_CGRectStandardize", &standard);
    add(*f, "_CGRectIntersectsRect", +[](CGRect a, CGRect b) { return !is_null(common(a, b)); });
    add(*f, "_CGRectContainsRect", +[](CGRect a, CGRect b) { return same(common(a, b), standard(b)); });
    add(*f, "_CGRectEqualToRect", +[](CGRect a, CGRect b) { return same(standard(a), standard(b)); });
    add(*f, "_CGRectIsNull", +[](CGRect a) { return is_null(a); });
    add(*f, "_CGRectIsEmpty", +[](CGRect a) { return is_null(a) || a.size.width == 0 || a.size.height == 0; });
    add(*f, "_CGRectIsInfinite", +[](CGRect a) { return a.size.width > 1e38 && a.size.height > 1e38; });
    add(*f, "_CGRectIntegral", +[](CGRect a) -> CGRect {
        a = standard(a);
        const double x = std::floor(a.origin.x), y = std::floor(a.origin.y);
        return {{x, y}, {std::ceil(a.origin.x + a.size.width) - x, std::ceil(a.origin.y + a.size.height) - y}};
    });
    return f;
}

}  // namespace

bool graphics_call(const std::string& name, uint32_t* r) {
    static const Functions* const table = functions();
    const auto it = table->find(name);
    if (it == table->end()) return false;
    it->second(r);
    return true;
}

}  // namespace app::armv7
