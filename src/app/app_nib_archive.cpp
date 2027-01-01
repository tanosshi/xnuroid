// NIBArchive, the container modern Xcode compiles storyboards and nibs into: flat tables of objects, keys, values and
// class names with varint-coded references. It is turned into the property list a keyed archive has, so both formats
// share one decoder (app_nib.cpp) and guest classes are created through their own -initWithCoder:.
#include <cstring>

#include "app_view.hpp"

namespace app {

namespace {

struct Reader {
    const uint8_t* d;
    size_t n, p = 0;
    bool ok = true;
    bool need(size_t k) { if (p > n || k > n - p) ok = false; return ok; }
    template <class T> T get() { T v{}; if (need(sizeof v)) { std::memcpy(&v, d + p, sizeof v); p += sizeof v; } return v; }
    uint64_t varint() {
        uint64_t r = 0;
        for (int shift = 0; shift < 64 && need(1); shift += 7) { const uint8_t b = d[p++]; r |= static_cast<uint64_t>(b & 0x7f) << shift; if (b & 0x80) break; }
        return r;
    }
    std::string bytes(size_t k) { if (!need(k)) return ""; std::string s(reinterpret_cast<const char*>(d + p), k); p += k; return s; }
};
struct Object { size_t cls, first, count; };
struct Value { size_t key; int type; id value; int64_t ref; };   // value: +0, owned by the pool
struct Name { std::string name; std::vector<int32_t> fallbacks; };

id uid(int64_t n) { id d = autorelease(dict_new()); dict_set(d, "CF$UID", num_i(n)); return d; }

// CGPoint, CGSize, CGRect and UIEdgeInsets are a type byte (6: floats, 7: doubles) and the packed numbers; a keyed
// archive has them as strings.
id blob(const std::string& b) {
    const size_t unit = !b.empty() && b[0] == 7 ? 8 : !b.empty() && b[0] == 6 ? 4 : 0;
    const size_t count = unit ? (b.size() - 1) / unit : 0;
    if (!unit || (b.size() - 1) % unit || (count != 2 && count != 4)) return autorelease(data_new(b.data(), b.size()));
    double v[4] = {};
    for (size_t i = 0; i < count; ++i) {
        if (unit == 8) std::memcpy(&v[i], b.data() + 1 + i * 8, 8);
        else { float f; std::memcpy(&f, b.data() + 1 + i * 4, 4); v[i] = f; }
    }
    char s[160];
    if (count == 2) snprintf(s, sizeof s, "{%.17g, %.17g}", v[0], v[1]);
    else snprintf(s, sizeof s, "{{%.17g, %.17g}, {%.17g, %.17g}}", v[0], v[1], v[2], v[3]);
    return str(s);
}

}  // namespace

bool is_nib_archive(const std::string& data) { return data.size() >= 50 && std::memcmp(data.data(), "NIBArchive", 10) == 0; }

id nib_archive_plist(const std::string& data) {
    if (!is_nib_archive(data)) return nullptr;
    Reader r{reinterpret_cast<const uint8_t*>(data.data()), data.size()};
    r.p = 18;
    uint32_t head[8];
    for (uint32_t& h : head) h = r.get<uint32_t>();
    for (int i = 0; i < 8; i += 2) if (head[i] > r.n || head[i + 1] > r.n) return nullptr;
    std::vector<Object> objects(head[0]);
    r.p = head[1];
    for (Object& o : objects) { o.cls = r.varint(); o.first = r.varint(); o.count = r.varint(); }
    std::vector<std::string> keys(head[2]);
    r.p = head[3];
    for (std::string& k : keys) k = r.bytes(r.varint());
    std::vector<Value> values(head[4]);
    r.p = head[5];
    for (Value& v : values) {
        if (!r.ok) return nullptr;
        v = {static_cast<size_t>(r.varint()), r.get<uint8_t>(), nullptr, -1};
        switch (v.type) {
            case 0: v.value = num_i(r.get<int8_t>()); break;
            case 1: v.value = num_i(r.get<int16_t>()); break;
            case 2: v.value = num_i(r.get<int32_t>()); break;
            case 3: v.value = num_i(r.get<int64_t>()); break;
            case 4: case 5: v.value = num_b(v.type == 5); break;
            case 6: v.value = num_d(r.get<float>()); break;
            case 7: v.value = num_d(r.get<double>()); break;
            case 8: { const std::string b = r.bytes(r.varint()); v.value = v.key < keys.size() && keys[v.key] == "NS.bytes" ? autorelease(data_new(b.data(), b.size())) : blob(b); break; }
            case 9: break;
            case 10: v.ref = r.get<uint32_t>(); break;
            default: return nullptr;
        }
    }
    std::vector<Name> names(head[6]);
    r.p = head[7];
    for (Name& c : names) {
        const size_t length = r.varint(), extra = r.varint();
        for (size_t i = 0; i < extra && r.ok; ++i) c.fallbacks.push_back(r.get<int32_t>());
        c.name = r.bytes(length);
        while (!c.name.empty() && !c.name.back()) c.name.pop_back();
        if (c.name == "NSLocalizableString") c.name = "NSString";
    }
    if (!r.ok || objects.empty()) return nullptr;

    // $objects: "$null", the archive's objects, then one class description for each name
    const int64_t class_base = 1 + static_cast<int64_t>(objects.size());
    std::vector<id> out{str("$null")};
    for (const Object& o : objects) {
        if (o.first > values.size() || o.count > values.size() - o.first || o.cls >= names.size()) return nullptr;
        id d = autorelease(dict_new());
        dict_set(d, "$class", uid(class_base + static_cast<int64_t>(o.cls)));
        const std::string& cn = names[o.cls].name;
        const bool dictionary = cn == "NSDictionary" || cn == "NSMutableDictionary";
        const bool list = dictionary || cn == "NSArray" || cn == "NSMutableArray" || cn == "NSSet" || cn == "NSMutableSet";
        std::vector<id> items[2];
        size_t n = 0;
        for (size_t i = o.first; i < o.first + o.count; ++i) {
            const Value& v = values[i];
            if (v.key >= keys.size()) return nullptr;
            id value = v.type == 10 ? uid(v.ref + 1) : v.value;
            if (list) { if (keys[v.key] != "NSInlinedValue" && value) items[dictionary ? n++ % 2 : 0].push_back(value); }
            else if (value) dict_set(d, str(keys[v.key]), value);
        }
        if (dictionary) { dict_set(d, "NS.keys", arr(items[0])); dict_set(d, "NS.objects", arr(items[1])); }
        else if (list) dict_set(d, "NS.objects", arr(items[0]));
        out.push_back(d);
    }
    for (const Name& c : names) {
        std::vector<id> chain{str(c.name)};
        for (int32_t f : c.fallbacks) if (f >= 0 && static_cast<size_t>(f) < names.size()) chain.push_back(str(names[static_cast<size_t>(f)].name));
        id d = autorelease(dict_new());
        dict_set(d, "$classname", str(c.name));
        dict_set(d, "$classes", arr(chain));
        out.push_back(d);
    }
    id root = dict_new();                                 // +1, like plist_parse
    dict_set(root, "$objects", arr(out));
    dict_set(root, "$top", out[1]);
    return root;
}

}  // namespace app
