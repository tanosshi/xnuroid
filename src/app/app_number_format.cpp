// NSNumberFormatter: decimal, currency, percent and scientific styles with the locale's separators, grouping, digit limits,
// rounding modes and lenient-enough parsing. Digits come from the shortest decimal that names the double, as on iOS, so
// 0.1 + 0.2 rounds from "0.30000000000000004" and never from its binary expansion.
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <map>

#include "app.hpp"

namespace app {
namespace {

struct Format : Ext {
    long style = 0, min_int = 1, max_int = 2000000000, min_frac = 0, max_frac = 0, min_sig = 1, max_sig = 6, group = 3, rounding = 4;
    bool grouping = false, always_point = false, significant = false, decimals = false, max_set = false, min_set = false, grouping_set = false;
    double multiplier = 1;
    bool multiplier_set = false;
    id locale = nullptr;
    std::map<std::string, id> text;                       // explicitly set symbols and affixes
    ~Format() override { release(locale); for (auto& t : text) release(t.second); }
};
Format* fx(id f) { return ext_get<Format>(f); }

void set_style(Format* e, long s) {
    e->style = s;
    if (!e->grouping_set) e->grouping = s == 1 || s == 2 || s == 3 || s == 8 || s == 9 || s == 10;
    if (!e->max_set) e->max_frac = s == 1 ? 3 : s == 2 || s == 8 || s == 9 || s == 10 ? 2 : s == 4 ? 340 : 0;
    if (!e->min_set) e->min_frac = s == 2 || s == 8 || s == 9 || s == 10 ? 2 : 0;
    if (!e->multiplier_set) e->multiplier = s == 3 ? 100 : 1;
}
std::string symbol(Format* e, const char* key, const char* locale_key, const char* otherwise) {
    if (auto it = e->text.find(key); it != e->text.end() && it->second) return utf8(it->second);
    if (locale_key) {
        id l = e->locale ? e->locale : send_cls(class_named("NSLocale"), "currentLocale");
        id v = l ? send(l, "objectForKey:", str(locale_key)) : nullptr;
        if (v && is_string(v) && !utf8(v).empty()) return utf8(v);
    }
    return otherwise;
}
std::string point(Format* e) { return symbol(e, "decimalSeparator", "kCFLocaleDecimalSeparatorKey", "."); }
std::string comma(Format* e) { return symbol(e, "groupingSeparator", "kCFLocaleGroupingSeparatorKey", ","); }
std::string money(Format* e) { return symbol(e, "currencySymbol", "kCFLocaleCurrencySymbolKey", "$"); }

struct Digits { bool negative = false, finite = true, nan = false; std::string d; long point = 0; };   // 0.d * 10^point, no trailing zeros
Digits digits_of(const std::string& s) {
    Digits r;
    size_t i = 0;
    if (i < s.size() && (s[i] == '-' || s[i] == '+')) r.negative = s[i++] == '-';
    bool dot = false;
    for (; i < s.size(); ++i) {
        if (s[i] == '.') { dot = true; continue; }
        if (s[i] == 'e' || s[i] == 'E') { r.point += std::strtol(s.c_str() + i + 1, nullptr, 10); break; }
        if (s[i] < '0' || s[i] > '9') break;
        if (r.d.empty() && s[i] == '0') { if (dot) --r.point; continue; }
        r.d.push_back(s[i]);
        if (!dot) ++r.point;
    }
    while (!r.d.empty() && r.d.back() == '0') r.d.pop_back();
    if (r.d.empty()) r.point = 0;
    return r;
}
Digits digits_of(id n, double multiplier) {
    static const Class exact = class_named("NSDecimalNumber");
    if (multiplier == 1 && is_kind(n, exact) && std::isfinite(num_dval(n))) return digits_of(utf8(send(n, "stringValue")));
    if (multiplier == 1 && !is_float_number(n)) return digits_of(std::to_string(num_ival(n)));
    const double v = num_dval(n) * multiplier;
    if (!std::isfinite(v)) { Digits r; r.finite = false; r.nan = std::isnan(v); r.negative = v < 0; return r; }
    char b[40];
    for (int p = 1; p <= 17; ++p) { std::snprintf(b, sizeof b, "%.*e", p - 1, v); if (std::strtod(b, nullptr) == v) break; }
    return digits_of(b);
}
// Keeps `keep` digits (which may be zero or negative: everything goes).
void round_to(Digits& r, long keep, long mode) {
    if (keep >= static_cast<long>(r.d.size()) || r.d.empty()) return;
    const char first = keep >= 0 ? r.d[static_cast<size_t>(keep)] : '0';
    const bool rest = keep < 0 || r.d.size() > static_cast<size_t>(keep) + 1;
    const int half = first > '5' || (first == '5' && rest) ? 1 : first == '5' ? 0 : -1;
    const bool odd = keep > 0 && ((r.d[static_cast<size_t>(keep) - 1] - '0') & 1);
    bool up = false;
    switch (mode) {
        case 0: up = !r.negative; break;                  // ceiling
        case 1: up = r.negative; break;                   // floor
        case 2: up = false; break;                        // down
        case 3: up = true; break;                         // up
        case 5: up = half > 0; break;                     // half down
        case 6: up = half >= 0; break;                    // half up
        default: up = half > 0 || (half == 0 && odd);     // half even
    }
    const long exponent = r.point - keep;                 // what one unit of the last kept digit is worth
    r.d.resize(static_cast<size_t>(std::max(0L, keep)));
    if (up) {
        size_t i = r.d.size();
        while (i && r.d[i - 1] == '9') r.d[--i] = '0';
        if (i) ++r.d[i - 1];
        else if (keep > 0) { r.d.insert(r.d.begin(), '1'); ++r.point; }
        else { r.d = "1"; r.point = exponent + 1; }
    }
    while (!r.d.empty() && r.d.back() == '0') r.d.pop_back();
    if (r.d.empty()) r.point = 0;
}

std::string format(Format* e, id n) {
    if (!n) return "";
    Digits r = digits_of(n, e->multiplier);
    std::string body;
    if (!r.finite) body = r.nan ? symbol(e, "notANumberSymbol", nullptr, "NaN") : symbol(e, "positiveInfinitySymbol", nullptr, "∞");
    else if (e->style == 4) {
        round_to(r, std::min(e->max_frac, 340L) + 1, e->rounding);
        std::string m = r.d.empty() ? "0" : r.d;
        body = m.substr(0, 1);
        std::string frac = m.substr(1);
        while (static_cast<long>(frac.size()) < e->min_frac) frac.push_back('0');
        if (!frac.empty() || e->always_point) body += point(e) + frac;
        body += symbol(e, "exponentSymbol", nullptr, "E") + std::to_string(r.d.empty() ? 0 : r.point - 1);
    } else {
        round_to(r, e->significant ? e->max_sig : r.point + e->max_frac, e->rounding);
        std::string whole, frac;
        for (long i = 0; i < r.point; ++i) whole.push_back(i < static_cast<long>(r.d.size()) ? r.d[static_cast<size_t>(i)] : '0');
        if (r.point < 0) frac.assign(static_cast<size_t>(-r.point), '0');
        if (static_cast<long>(r.d.size()) > r.point) frac += r.d.substr(static_cast<size_t>(std::max(0L, r.point)));
        if (r.d.empty()) frac.clear();
        const long least = e->significant ? std::max(0L, e->min_sig - static_cast<long>(whole.size())) : e->min_frac;
        while (static_cast<long>(frac.size()) < least) frac.push_back('0');
        while (static_cast<long>(whole.size()) < e->min_int) whole.insert(whole.begin(), '0');
        if (static_cast<long>(whole.size()) > e->max_int) whole.erase(0, whole.size() - static_cast<size_t>(e->max_int));
        if (e->grouping && e->group > 0) {
            const std::string sep = comma(e);
            for (long i = static_cast<long>(whole.size()) - e->group; i > 0; i -= e->group) whole.insert(static_cast<size_t>(i), sep);
        }
        body = whole;
        if (!frac.empty() || e->always_point) body += point(e) + frac;
    }
    const bool negative = r.negative && (!r.finite || !r.d.empty());
    std::string before, after;
    if (e->style == 2 || e->style == 9 || e->style == 10) before = money(e);
    if (e->style == 3) after = symbol(e, "percentSymbol", nullptr, "%");
    auto affix = [&](const char* key, std::string& to) { if (auto it = e->text.find(key); it != e->text.end()) { to = it->second ? utf8(it->second) : ""; return true; } return false; };
    if (negative) {
        if (!affix("negativePrefix", before)) before = symbol(e, "minusSign", nullptr, "-") + before;
        affix("negativeSuffix", after);
    } else {
        affix("positivePrefix", before);
        affix("positiveSuffix", after);
    }
    return before + body + after;
}

id parse(Format* e, id s) {
    if (!s) return nullptr;
    std::string t = utf8(s);
    auto trim = [&] { while (!t.empty() && std::isspace(static_cast<unsigned char>(t.front()))) t.erase(0, 1); while (!t.empty() && std::isspace(static_cast<unsigned char>(t.back()))) t.pop_back(); };
    auto drop = [&](const std::string& p) { if (p.empty() || t.compare(0, p.size(), p)) return false; t.erase(0, p.size()); return true; };
    trim();
    const bool negative = drop(symbol(e, "minusSign", nullptr, "-")) || drop("\u2212");
    if (e->style == 2) drop(money(e));
    double scale = 1;
    if (e->style == 3) { const std::string p = symbol(e, "percentSymbol", nullptr, "%"); if (t.size() >= p.size() && !t.compare(t.size() - p.size(), p.size(), p)) t.resize(t.size() - p.size()); scale = 1 / e->multiplier; }
    trim();
    const std::string dot = point(e), sep = comma(e), exponent = symbol(e, "exponentSymbol", nullptr, "E");
    std::string plain;
    bool any = false, fraction = false, power = false;
    for (size_t i = 0; i < t.size();) {
        if (t[i] >= '0' && t[i] <= '9') { plain.push_back(t[i++]); any = true; }
        else if (!fraction && !power && !t.compare(i, dot.size(), dot)) { plain.push_back('.'); i += dot.size(); fraction = true; }
        else if (e->grouping && any && !fraction && !power && !t.compare(i, sep.size(), sep)) i += sep.size();
        else if (any && !power && (!t.compare(i, exponent.size(), exponent) || t[i] == 'e')) { plain.push_back('e'); i += t[i] == 'e' ? 1 : exponent.size(); power = true; if (i < t.size() && (t[i] == '-' || t[i] == '+')) plain.push_back(t[i++]); }
        else return nullptr;
    }
    if (!any) return nullptr;
    if (negative) plain.insert(plain.begin(), '-');
    if (e->decimals) return send_cls(class_named("NSDecimalNumber"), "decimalNumberWithString:", str(plain));
    const double v = std::strtod(plain.c_str(), nullptr) * scale;
    if (!fraction && !power && scale == 1 && std::fabs(v) < 9e18) return num_i(std::strtoll(plain.c_str(), nullptr, 10));
    return num_d(v);
}

}  // namespace

void init_number_format() {
    Class F = def_class("NSNumberFormatter", "NSFormatter");
    def(F, "numberStyle", +[](id f, SEL) -> long { return fx(f)->style; });
    def(F, "setNumberStyle:", +[](id f, SEL, long s) { set_style(fx(f), s); });
    def(F, "setFormatterBehavior:", +[](id, SEL, NSUInteger) {});
    def(F, "setLenient:", +[](id, SEL, bool) {});
    def(F, "locale", +[](id f, SEL) -> id { return fx(f)->locale ? fx(f)->locale : send_cls(class_named("NSLocale"), "currentLocale"); });
    def(F, "setLocale:", +[](id f, SEL, id l) { retain(l); release(fx(f)->locale); fx(f)->locale = l; });
#define COUNT(GET, SET, FIELD, ...)                                                            \
    def(F, GET, +[](id f, SEL) -> long { return fx(f)->FIELD; });                              \
    def(F, SET, +[](id f, SEL, long n) { Format* e = fx(f); e->FIELD = std::max(0L, n); __VA_ARGS__; })
    COUNT("minimumIntegerDigits", "setMinimumIntegerDigits:", min_int);
    COUNT("maximumIntegerDigits", "setMaximumIntegerDigits:", max_int);
    COUNT("minimumFractionDigits", "setMinimumFractionDigits:", min_frac, e->min_set = true; if (e->max_frac < n) e->max_frac = n);
    COUNT("maximumFractionDigits", "setMaximumFractionDigits:", max_frac, e->max_set = true; if (e->min_frac > n) e->min_frac = n);
    COUNT("minimumSignificantDigits", "setMinimumSignificantDigits:", min_sig, e->significant = true);
    COUNT("maximumSignificantDigits", "setMaximumSignificantDigits:", max_sig, e->significant = true);
    COUNT("groupingSize", "setGroupingSize:", group);
    COUNT("roundingMode", "setRoundingMode:", rounding);
#undef COUNT
#define FLAG(GET, SET, FIELD, ...)                                                             \
    def(F, GET, +[](id f, SEL) -> bool { return fx(f)->FIELD; });                              \
    def(F, SET, +[](id f, SEL, bool b) { Format* e = fx(f); e->FIELD = b; __VA_ARGS__; })
    FLAG("usesGroupingSeparator", "setUsesGroupingSeparator:", grouping, e->grouping_set = true);
    FLAG("alwaysShowsDecimalSeparator", "setAlwaysShowsDecimalSeparator:", always_point);
    FLAG("usesSignificantDigits", "setUsesSignificantDigits:", significant);
    FLAG("generatesDecimalNumbers", "setGeneratesDecimalNumbers:", decimals);
#undef FLAG
    def(F, "multiplier", +[](id f, SEL) -> id { return num_d(fx(f)->multiplier); });
    def(F, "setMultiplier:", +[](id f, SEL, id n) { Format* e = fx(f); e->multiplier = n ? num_dval(n) : 1; e->multiplier_set = n != nullptr; });
#define TEXT(GET, SET, VALUE)                                                                  \
    def(F, GET, +[](id f, SEL) -> id { [[maybe_unused]] Format* e = fx(f); auto it = e->text.find(GET); return it != e->text.end() && it->second ? it->second : str(VALUE); }); \
    def(F, SET, +[](id f, SEL, id s) { id& t = fx(f)->text[GET]; id n = s ? send(s, "copy") : nullptr; release(t); t = n; })
    TEXT("decimalSeparator", "setDecimalSeparator:", point(e));
    TEXT("groupingSeparator", "setGroupingSeparator:", comma(e));
    TEXT("currencySymbol", "setCurrencySymbol:", money(e));
    TEXT("currencyCode", "setCurrencyCode:", symbol(e, "currencyCode", "currency", "USD"));
    TEXT("minusSign", "setMinusSign:", "-");
    TEXT("plusSign", "setPlusSign:", "+");
    TEXT("percentSymbol", "setPercentSymbol:", "%");
    TEXT("exponentSymbol", "setExponentSymbol:", "E");
    TEXT("notANumberSymbol", "setNotANumberSymbol:", "NaN");
    TEXT("nilSymbol", "setNilSymbol:", "");
    TEXT("positiveInfinitySymbol", "setPositiveInfinitySymbol:", "∞");
    TEXT("positivePrefix", "setPositivePrefix:", "");
    TEXT("positiveSuffix", "setPositiveSuffix:", "");
    TEXT("negativePrefix", "setNegativePrefix:", "-");
    TEXT("negativeSuffix", "setNegativeSuffix:", "");
#undef TEXT
    def(F, "stringFromNumber:", +[](id f, SEL, id n) -> id { return n ? str(format(fx(f), n)) : nullptr; });
    def(F, "stringForObjectValue:", +[](id f, SEL, id n) -> id { return n && is_number(n) ? str(format(fx(f), n)) : nullptr; });
    def(F, "numberFromString:", +[](id f, SEL, id s) -> id { return parse(fx(f), s); });
    defc(F, "localizedStringFromNumber:numberStyle:", +[](id, SEL, id n, long s) -> id { Format e; set_style(&e, s); return n ? str(format(&e, n)) : nullptr; });
}

}  // namespace app
