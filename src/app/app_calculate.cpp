// The private Calculate.framework, which is not part of an app's bundle: Apple's Calculator hands it an expression in
// text and gets the answer back in text. Values are quad precision; an answer keeps the digits that survive rounding.
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "app.hpp"

namespace {

using Real = long double;
const Real kPi = 3.14159265358979323846264338327950288L;
constexpr Real kNoise = 1e-31L;       // what rounding leaves where the exact result is zero
constexpr int kDigits = 30;

Real settled(Real v, Real scale) { return std::fabs(v) < scale * kNoise ? 0 : v; }

// The app writes pi with thirty digits, so a multiple of it misses the zeros of sine and cosine by about that much.
Real waves(Real v, Real x) { return std::fabs(v) < 1e-28L * std::fmax(1.0L, std::fabs(x)) ? 0 : v; }
Real tangent(Real x) { const Real c = waves(cosl(x), x); return c == 0 ? Real(NAN) : waves(sinl(x), x) / c; }
Real radians(Real degrees) { return fmodl(degrees, 360.0L) * kPi / 180; }
Real degrees(Real radians) { return radians * 180 / kPi; }

struct Function { const char* name; Real (*fn)(Real); };
const Function kFunctions[] = {
    {"sin", +[](Real x) { return waves(sinl(x), x); }},
    {"cos", +[](Real x) { return waves(cosl(x), x); }},
    {"tan", &tangent},
    {"sind", +[](Real x) { return waves(sinl(radians(x)), 1); }},
    {"cosd", +[](Real x) { return waves(cosl(radians(x)), 1); }},
    {"tand", +[](Real x) { return tangent(radians(x)); }},
    {"asind", +[](Real x) { return degrees(asinl(x)); }},
    {"acosd", +[](Real x) { return degrees(acosl(x)); }},
    {"atand", +[](Real x) { return degrees(atanl(x)); }},
    {"asin", +[](Real x) { return asinl(x); }},   {"acos", +[](Real x) { return acosl(x); }},
    {"atan", +[](Real x) { return atanl(x); }},   {"sinh", +[](Real x) { return sinhl(x); }},
    {"cosh", +[](Real x) { return coshl(x); }},   {"tanh", +[](Real x) { return tanhl(x); }},
    {"asinh", +[](Real x) { return asinhl(x); }}, {"acosh", +[](Real x) { return acoshl(x); }},
    {"atanh", +[](Real x) { return atanhl(x); }}, {"exp", +[](Real x) { return expl(x); }},
    {"ln", +[](Real x) { return logl(x); }},      {"log", +[](Real x) { return log10l(x); }},
    {"log10", +[](Real x) { return log10l(x); }}, {"log2", +[](Real x) { return log2l(x); }},
    {"sqrt", +[](Real x) { return sqrtl(x); }},   {"cbrt", +[](Real x) { return cbrtl(x); }},
    {"abs", +[](Real x) { return fabsl(x); }},    {"fabs", +[](Real x) { return fabsl(x); }},
    {"floor", +[](Real x) { return floorl(x); }}, {"ceil", +[](Real x) { return ceill(x); }},
    {"factorial", nullptr},
};

Real factorial(Real x) {
    if (x < 0 && x == std::floor(x)) return NAN;
    if (x != std::floor(x) || x > 1754) return tgammal(x + 1);
    Real v = 1;
    for (Real k = 2; k <= x; ++k) v *= k;
    return v;
}
Real power(Real x, Real y) {
    // An odd root of a negative number, which arrives as pow(-8,(1.0/3)).
    if (x < 0 && y != std::floor(y)) {
        const Real root = std::round(1 / y);
        if (std::fabs(1 / y - root) < 1e-25L && std::fmod(root, 2.0L) != 0) return -power(-x, y);
    }
    const Real v = powl(x, y), whole = std::round(v);
    return std::fabs(v - whole) < std::fabs(v) * kNoise * 10 ? whole : v;
}

class Expression {
public:
    explicit Expression(const char* text) : at_(text) {}
    bool evaluate(Real* out) {
        *out = sum() + 0.0L;                              // a negative zero shows as 0
        return !bad_ && !peek() && std::isfinite(*out);
    }

private:
    char peek() { while (std::isspace(static_cast<unsigned char>(*at_))) ++at_; return *at_; }
    bool take(char c) { if (peek() != c) return false; ++at_; return true; }
    Real fail() { bad_ = true; return 0; }

    Real sum() {
        Real v = product();
        for (;;) {
            const bool minus = peek() == '-';
            if (!minus && peek() != '+') return v;
            ++at_;
            const Real r = product();
            v = settled(minus ? v - r : v + r, std::fmax(std::fabs(v), std::fabs(r)));
        }
    }
    Real product() {
        Real v = sign();
        for (;;) {
            if (take('*')) v *= sign();
            else if (take('/')) v /= sign();
            else if (take('%')) v = fmodl(v, sign());
            else return v;
        }
    }
    Real sign() {
        if (++depth_ > 400) return fail();
        const Real v = take('-') ? -sign() : take('+') ? sign() : raised();
        --depth_;
        return v;
    }
    Real raised() {
        Real v = atom();
        while (take('!')) v = factorial(v);
        return take('^') ? power(v, sign()) : v;
    }
    Real atom() {
        const char c = peek();
        if (take('(')) {
            const Real v = sum();
            return take(')') ? v : fail();
        }
        if (std::isdigit(static_cast<unsigned char>(c)) || c == '.') {
            char* end = nullptr;
            const Real v = strtold(at_, &end);
            at_ = end;
            return v;
        }
        std::string name;
        while (std::isalnum(static_cast<unsigned char>(*at_))) name.push_back(*at_++);
        if (name == "pi") return kPi;
        if (name == "e") return expl(1);
        if (name.empty() || !take('(')) return fail();
        const Real x = sum();
        if (name == "pow") {
            if (!take(',')) return fail();
            const Real y = sum();
            return take(')') ? power(x, y) : fail();
        }
        if (!take(')')) return fail();
        for (const Function& f : kFunctions) if (name == f.name) return f.fn ? f.fn(x) : factorial(x);
        return fail();
    }

    const char* at_;
    int depth_ = 0;
    bool bad_ = false;
};

}  // namespace

// int CalculatePerformExpression(char* expression, int significantDigits, int flags, char* answer): 1 when it has one.
// `answer` has room for the digits asked for.
extern "C" int app_CalculatePerformExpression(const char* expression, int digits, int, char* answer) {
    Real v = 0;
    if (!expression || !answer || digits < 1 || !Expression(expression).evaluate(&v)) {
        app::log("calculate: no answer for \"%s\"", expression ? expression : "");
        return 0;
    }
    char text[64];
    for (int n = std::min(digits, kDigits); n > 0; --n) {
        if (std::snprintf(text, sizeof text, "%.*Lg", n, v) <= digits) break;
    }
    // The app feeds an answer back as text, so a chain such as 1/3 then *3 is off by one in the last digit. An answer that
    // close to a short decimal is that decimal.
    char near[64];
    std::snprintf(near, sizeof near, "%.*Lg", kDigits - 3, v);
    const auto figures = std::count_if(near, near + std::strcspn(near, "e"), [](char c) { return c >= '0' && c <= '9'; });
    std::strcpy(answer, figures <= kDigits - 10 && std::strlen(near) < std::strlen(text) ? near : text);
    return 1;
}
