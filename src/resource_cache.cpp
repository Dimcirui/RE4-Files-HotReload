#include <Windows.h>
#include <algorithm>
#include <cstring>
#include <cwctype>
#include <unordered_set>

#include <reframework/API.hpp>

#include "memory_scan.hpp"
#include "resource_cache.hpp"

namespace hr {

namespace {
// ResourceManager (see resource_cache.hpp)
constexpr uintptr_t RM_QUEUE_TAIL = 0x68;
constexpr uintptr_t RM_QUEUE_POOL = 0xA8;
constexpr uintptr_t RM_RESOURCE_THREAD = 0x3E8;
constexpr uintptr_t RM_LOCK = 0x410;
constexpr uintptr_t RM_EVENT = 0x440;
constexpr uintptr_t RM_MAP = 0xC48;
constexpr uintptr_t RM_SIZE = 0xC50;
constexpr uintptr_t RM_TYPE_MAP = 0xC58;
constexpr uintptr_t RM_TYPE_MAP_SIZE = 0xC60;

// MSVC std::map node
constexpr uintptr_t MAP_LEFT = 0x00;
constexpr uintptr_t MAP_PARENT = 0x08;
constexpr uintptr_t MAP_RIGHT = 0x10;
constexpr uintptr_t MAP_ISNIL = 0x19;
constexpr uintptr_t MAP_KEY = 0x20;
constexpr uintptr_t MAP_VALUE = 0x28;

constexpr uintptr_t RES_PATH = 0x8;
constexpr uintptr_t RES_REFCOUNT = 0x28;
constexpr uintptr_t RES_KEY = 0x30;
constexpr uintptr_t RES_READY = 0x38;

constexpr uintptr_t RETYPE_NAME = 0x20;
constexpr uint64_t MAX_TYPE_ENTRIES = 4096;
constexpr size_t MAX_PATH_CHARS = 512;
constexpr uint64_t PTR_MASK = 0xFFFFFFFFFFFFull; // Tagged pointers of the destroy queue: low 48 bits pointer, high 16 bits tag

// Raw reads live in functions without C++ objects so SEH can be used
bool safe_read_u64(uintptr_t addr, uint64_t& out) {
    __try {
        out = *(volatile uint64_t*)addr;
        return true;
    } __except (read_fault_filter(GetExceptionInformation())) {
        return false;
    }
}

bool safe_read_u8(uintptr_t addr, uint8_t& out) {
    __try {
        out = *(volatile uint8_t*)addr;
        return true;
    } __except (read_fault_filter(GetExceptionInformation())) {
        return false;
    }
}

size_t safe_read_wstr(uintptr_t addr, wchar_t* buf, size_t cap) {
    __try {
        size_t i = 0;
        for (; i + 1 < cap; ++i) {
            wchar_t c = ((volatile wchar_t*)addr)[i];
            if (c == 0) break;
            buf[i] = c;
        }
        buf[i] = 0;
        return i;
    } __except (read_fault_filter(GetExceptionInformation())) {
        buf[0] = 0;
        return 0;
    }
}

size_t safe_read_str(uintptr_t addr, char* buf, size_t cap) {
    __try {
        size_t i = 0;
        for (; i + 1 < cap; ++i) {
            char c = ((volatile char*)addr)[i];
            if (c == 0) break;
            buf[i] = c;
        }
        buf[i] = 0;
        return i;
    } __except (read_fault_filter(GetExceptionInformation())) {
        buf[0] = 0;
        return 0;
    }
}

// A node that cannot be read counts as the head (stops every walk)
bool map_isnil(uintptr_t node) {
    uint8_t v = 0;
    return node == 0 || !safe_read_u8(node + MAP_ISNIL, v) || v != 0;
}

uintptr_t map_left(uintptr_t n) {
    uint64_t v = 0;
    return safe_read_u64(n + MAP_LEFT, v) ? (uintptr_t)v : 0;
}
uintptr_t map_right(uintptr_t n) {
    uint64_t v = 0;
    return safe_read_u64(n + MAP_RIGHT, v) ? (uintptr_t)v : 0;
}
uintptr_t map_parent(uintptr_t n) {
    uint64_t v = 0;
    return safe_read_u64(n + MAP_PARENT, v) ? (uintptr_t)v : 0;
}

// In-order successor (std::_Tree_unchecked_const_iterator::operator++); returns the head after the last node, 0 if the tree is unreadable
uintptr_t map_next(uintptr_t n) {
    const auto r = map_right(n);
    if (r == 0) return 0;
    if (!map_isnil(r)) {
        auto m = r;
        for (int i = 0; i < 128; ++i) {
            const auto l = map_left(m);
            if (l == 0) return 0;
            if (map_isnil(l)) return m;
            m = l;
        }
        return 0;
    }
    auto p = map_parent(n);
    for (int i = 0; i < 128 && p != 0 && !map_isnil(p) && n == map_right(p); ++i) {
        n = p;
        p = map_parent(p);
    }
    return p;
}

std::string type_name_of(uintptr_t type) {
    uint64_t name = 0;
    if (type == 0 || !safe_read_u64(type + RETYPE_NAME, name) || name == 0) return {};
    char buf[160];
    safe_read_str((uintptr_t)name, buf, sizeof(buf));
    // Accept only printable type names (guards against reading unrelated memory if the layout does not match)
    for (const char* p = buf; *p; ++p) {
        if (*p < 0x20 || *p > 0x7E) return {};
    }
    return buf;
}

// The cache lock is a CRITICAL_SECTION (no shared mode); both wrappers take it exclusively
struct SharedLock {
    LPCRITICAL_SECTION l;
    explicit SharedLock(uintptr_t rm) : l((LPCRITICAL_SECTION)(rm + RM_LOCK)) { EnterCriticalSection(l); }
    ~SharedLock() { LeaveCriticalSection(l); }
};
using ExclusiveLock = SharedLock;

// Same per-character rule as normalize: '\\' treated as '/', lowercase
inline wchar_t fold_char(wchar_t c) {
    if (c == L'\\') return L'/';
    if (c >= L'A' && c <= L'Z') return (wchar_t)(c + (L'a' - L'A'));
    if (c >= 0x80) return (wchar_t)std::towlower(c);
    return c;
}

// Whether a resource path in engine memory equals the normalized path t (strip: like normalize, first skip a leading '/' and one '@'); compared in place
bool path_matches_at(uintptr_t str, const wchar_t* t, size_t n, bool strip = false) {
    __try {
        auto p = (const volatile wchar_t*)str;
        if (strip) {
            while (*p == L'/' || *p == L'\\') ++p;
            if (*p == L'@') ++p;
        }
        size_t i = 0;
        for (; i < n; ++i) {
            const wchar_t c = p[i];
            if (c == 0 || fold_char(c) != t[i]) return false;
        }
        return p[i] == 0;
    } __except (read_fault_filter(GetExceptionInformation())) {
        return false;
    }
}

bool path_prefix_at(uintptr_t str, const wchar_t* f, size_t n) {
    __try {
        const auto p = (const volatile wchar_t*)str;
        for (size_t i = 0; i < n; ++i) {
            const wchar_t c = p[i];
            if (c == 0 || fold_char(c) != f[i]) return false;
        }
        return true;
    } __except (read_fault_filter(GetExceptionInformation())) {
        return false;
    }
}

bool path_contains_at(uintptr_t str, const wchar_t* f, size_t n) {
    if (n == 0) return true;
    __try {
        const auto p = (const volatile wchar_t*)str;
        for (size_t i = 0; i < MAX_PATH_CHARS && p[i] != 0; ++i) {
            size_t k = 0;
            while (k < n && p[i + k] != 0 && fold_char(p[i + k]) == f[k]) ++k;
            if (k == n) return true;
        }
        return false;
    } __except (read_fault_filter(GetExceptionInformation())) {
        return false;
    }
}

// In-order walk of the cache tree; caller holds the lock. fn(node, resource) returns false to stop
template <typename F> void walk_nodes(uintptr_t rm, F&& fn) {
    uint64_t head = 0, size = 0;
    if (!safe_read_u64(rm + RM_MAP, head) || head == 0 || !safe_read_u64(rm + RM_SIZE, size)) return;
    uintptr_t node = map_left((uintptr_t)head); // Leftmost node (the head's left points to it; to the head itself when empty)
    // Defensive: at most size+16 nodes, to avoid looping forever if the tree is corrupt
    for (uint64_t steps = 0; node != 0 && node != (uintptr_t)head && !map_isnil(node) && steps < size + 16; ++steps) {
        uint64_t res = 0;
        if (!safe_read_u64(node + MAP_VALUE, res)) return;
        if (res != 0 && !fn(node, (uintptr_t)res)) return;
        node = map_next(node);
    }
}

// Node holding key (exact match), 0 if none; caller holds the lock
uintptr_t find_node(uintptr_t rm, uint64_t key) {
    uint64_t head = 0;
    if (!safe_read_u64(rm + RM_MAP, head) || head == 0) return 0;
    auto n = map_parent((uintptr_t)head); // Root
    for (int depth = 0; depth < 128 && n != 0 && !map_isnil(n); ++depth) {
        uint64_t k = 0;
        if (!safe_read_u64(n + MAP_KEY, k)) return 0;
        if (k == key) return n;
        n = key < k ? map_left(n) : map_right(n);
    }
    return 0;
}
}

namespace {
// Cache key = XXH64(UTF-16LE bytes of the resource path as is, seed 0xFFFFFFFF). create_resource (RE4R 0x39EF530) computes it in 0x39F66E0
// after skipping one leading '@'; case-sensitive. check_layout samples it at startup
bool g_key_lookup_ok = false;

uint64_t xxh64(const uint8_t* p, size_t len, uint64_t seed) {
    constexpr uint64_t P1 = 11400714785074694791ull, P2 = 14029467366897019727ull, P3 = 1609587929392839161ull,
                       P4 = 9650029242287828579ull, P5 = 2870177450012600261ull;
    const auto rotl = [](uint64_t x, int r) { return (x << r) | (x >> (64 - r)); };
    const auto round = [&](uint64_t acc, uint64_t in) { return rotl(acc + in * P2, 31) * P1; };
    const auto merge = [&](uint64_t h, uint64_t v) { return (h ^ round(0, v)) * P1 + P4; };
    const auto r64 = [](const uint8_t* q) { uint64_t v; memcpy(&v, q, 8); return v; };
    const auto r32 = [](const uint8_t* q) { uint32_t v; memcpy(&v, q, 4); return (uint64_t)v; };
    const uint8_t* const end = p + len;
    uint64_t h = 0;
    if (len >= 32) {
        uint64_t v1 = seed + P1 + P2, v2 = seed + P2, v3 = seed, v4 = seed - P1;
        for (; p + 32 <= end; p += 32) {
            v1 = round(v1, r64(p));
            v2 = round(v2, r64(p + 8));
            v3 = round(v3, r64(p + 16));
            v4 = round(v4, r64(p + 24));
        }
        h = rotl(v1, 1) + rotl(v2, 7) + rotl(v3, 12) + rotl(v4, 18);
        h = merge(merge(merge(merge(h, v1), v2), v3), v4);
    } else {
        h = seed + P5;
    }
    h += len;
    for (; p + 8 <= end; p += 8) h = rotl(h ^ round(0, r64(p)), 27) * P1 + P4;
    if (p + 4 <= end) {
        h = rotl(h ^ (r32(p) * P1), 23) * P2 + P3;
        p += 4;
    }
    for (; p < end; ++p) h = rotl(h ^ (*p * P5), 11) * P1;
    h ^= h >> 33;
    h *= P2;
    h ^= h >> 29;
    h *= P3;
    h ^= h >> 32;
    return h;
}

uint64_t path_key(const wchar_t* path, size_t n) {
    return xxh64((const uint8_t*)path, n * sizeof(wchar_t), 0xFFFFFFFFull);
}

uintptr_t first_with_key(uintptr_t rm, uint64_t key) {
    const auto n = find_node(rm, key);
    uint64_t res = 0;
    return n != 0 && safe_read_u64(n + MAP_VALUE, res) ? (uintptr_t)res : 0;
}

// Compute the key from the path as is and look it up in the tree; the resource path must equal normalized. Returns 0 if not found. Caller holds the lock
uintptr_t find_keyed(uintptr_t rm, const std::wstring& path, const std::wstring& normalized) {
    if (!g_key_lookup_ok || path.empty()) return 0;
    std::wstring k = path;
    for (auto& c : k) {
        if (c == L'\\') c = L'/';
    }
    size_t start = 0;
    while (start < k.size() && k[start] == L'/') ++start;
    if (start < k.size() && k[start] == L'@') ++start;
    const auto res = first_with_key(rm, path_key(k.c_str() + start, k.size() - start));
    uint64_t path_ptr = 0;
    if (res == 0 || !safe_read_u64(res + RES_PATH, path_ptr) || path_ptr == 0 ||
        !path_matches_at((uintptr_t)path_ptr, normalized.c_str(), normalized.size(), true)) {
        return 0;
    }
    return res;
}
}

uintptr_t ResourceCache::manager() {
    return (uintptr_t)reframework::API::get()->get_native_singleton("via.ResourceManager");
}

bool ResourceCache::validate(std::string& err) {
    const auto rm = manager();
    if (rm == 0) {
        err = "via.ResourceManager singleton not found";
        return false;
    }
    uint64_t head = 0, size = 0;
    uint8_t isnil = 0;
    if (!safe_read_u64(rm + RM_MAP, head) || !safe_read_u64(rm + RM_SIZE, size) || head == 0 || !safe_read_u8((uintptr_t)head + MAP_ISNIL, isnil)) {
        err = "failed to read the resource cache tree";
        return false;
    }
    if (isnil != 1 || size > 10000000ull) {
        char buf[256];
        sprintf_s(buf, "resource cache layout mismatch: head=%llx isnil=%u size=%llu", head, isnil, size);
        err = buf;
        return false;
    }
    return true;
}

std::wstring ResourceCache::normalize(std::wstring path) {
    for (auto& c : path) {
        c = c == L'\\' ? L'/' : (wchar_t)std::towlower(c);
    }
    while (!path.empty() && path.front() == L'/') path.erase(path.begin());
    if (!path.empty() && path.front() == L'@') path.erase(path.begin());
    return path;
}

bool ResourceCache::read_entry(uintptr_t res, ResourceEntry& out) {
    uint64_t path_ptr = 0, key = 0, ready = 0;
    if (!safe_read_u64(res + RES_PATH, path_ptr) ||
        !safe_read_u64(res + RES_KEY, key) || !safe_read_u64(res + RES_READY, ready)) {
        return false;
    }
    wchar_t buf[MAX_PATH_CHARS];
    safe_read_wstr((uintptr_t)path_ptr, buf, MAX_PATH_CHARS);
    out.resource = res;
    out.key = key;
    out.ready = (ready & 0xFF) != 0;
    out.path = buf;
    return true;
}

std::vector<ResourceEntry> ResourceCache::list(const std::wstring& filter, size_t limit, const std::vector<uintptr_t>& vtables) {
    std::vector<ResourceEntry> result{};
    const auto rm = manager();
    if (rm == 0) return result;

    const auto f = normalize(filter);
    SharedLock lock{rm};
    walk_nodes(rm, [&](uintptr_t node, uintptr_t res) {
        uint64_t path_ptr = 0, vt = 0;
        if (!vtables.empty() && (!safe_read_u64(res, vt) || std::find(vtables.begin(), vtables.end(), (uintptr_t)vt) == vtables.end())) return true;
        if (!f.empty() && (!safe_read_u64(res + RES_PATH, path_ptr) || path_ptr == 0 || !path_contains_at((uintptr_t)path_ptr, f.c_str(), f.size()))) {
            return true;
        }
        ResourceEntry e{};
        if (read_entry(res, e)) {
            safe_read_u64(node + MAP_KEY, e.node_key);
            result.push_back(std::move(e));
        }
        return result.size() < limit;
    });
    return result;
}

bool ResourceCache::path_matches(uintptr_t str, const std::wstring& normalized) {
    return str != 0 && path_matches_at(str, normalized.c_str(), normalized.size(), true);
}

std::unordered_map<std::wstring, uintptr_t> ResourceCache::find_many(const std::vector<std::wstring>& paths) {
    std::unordered_map<std::wstring, uintptr_t> found{};
    const auto rm = manager();
    if (rm == 0 || paths.empty()) return found;
    std::unordered_set<std::wstring> targets{};
    const auto ext_of = [](const std::wstring& n) {
        const auto dot = n.find_last_of(L'.');
        return dot == std::wstring::npos ? std::wstring{} : n.substr(dot);
    };
    std::unordered_map<std::wstring, uintptr_t> ext_vtable{};
    SharedLock lock{rm};
    for (const auto& p : paths) {
        auto n = normalize(p);
        if (found.contains(n)) continue;
        if (const auto keyed = find_keyed(rm, p, n); keyed != 0) {
            targets.erase(n);
            if (uint64_t vt = 0; safe_read_u64(keyed, vt) && vt != 0) ext_vtable.try_emplace(ext_of(n), (uintptr_t)vt);
            found.emplace(std::move(n), keyed);
        } else {
            targets.insert(std::move(n));
        }
    }
    if (targets.empty()) return found;
    const auto keyed_found = found.size();
    std::wstring prefix = *targets.begin();
    for (const auto& t : targets) {
        size_t i = 0;
        while (i < prefix.size() && i < t.size() && prefix[i] == t[i]) ++i;
        prefix.resize(i);
    }
    std::vector<uintptr_t> vtables{};
    for (const auto& t : targets) {
        const auto it = ext_vtable.find(ext_of(t));
        if (it == ext_vtable.end()) {
            vtables.clear();
            break;
        }
        if (std::find(vtables.begin(), vtables.end(), it->second) == vtables.end()) vtables.push_back(it->second);
    }
    walk_nodes(rm, [&](uintptr_t, uintptr_t res) {
        uint64_t path_ptr = 0, vt = 0;
        if (!vtables.empty() && (!safe_read_u64(res, vt) || std::find(vtables.begin(), vtables.end(), (uintptr_t)vt) == vtables.end())) return true;
        if (!safe_read_u64(res + RES_PATH, path_ptr) || path_ptr == 0) return true;
        if (!prefix.empty() && !path_prefix_at((uintptr_t)path_ptr, prefix.c_str(), prefix.size())) return true;
        wchar_t buf[MAX_PATH_CHARS];
        safe_read_wstr((uintptr_t)path_ptr, buf, MAX_PATH_CHARS);
        std::wstring p{buf};
        for (auto& c : p) c = fold_char(c);
        if (targets.contains(p)) found.try_emplace(std::move(p), res);
        return found.size() < keyed_found + targets.size();
    });
    return found;
}

uintptr_t ResourceCache::find(const std::wstring& path) {
    const auto rm = manager();
    if (rm == 0) return 0;

    const auto target = normalize(path);
    uintptr_t found = 0;
    SharedLock lock{rm};
    if (const auto keyed = find_keyed(rm, path, target); keyed != 0) return keyed;
    walk_nodes(rm, [&](uintptr_t, uintptr_t res) {
        uint64_t path_ptr = 0;
        if (!safe_read_u64(res + RES_PATH, path_ptr) || path_ptr == 0) return true;
        if (path_matches_at((uintptr_t)path_ptr, target.c_str(), target.size())) {
            found = res;
            return false;
        }
        return true;
    });
    return found;
}

std::vector<uintptr_t> ResourceCache::find_all(const std::wstring& path, uintptr_t vtable) {
    std::vector<uintptr_t> found{};
    const auto rm = manager();
    if (rm == 0) return found;
    const auto target = normalize(path);
    SharedLock lock{rm};
    walk_nodes(rm, [&](uintptr_t, uintptr_t res) {
        uint64_t path_ptr = 0, vt = 0;
        if (vtable != 0 && (!safe_read_u64(res, vt) || vt != vtable)) return true;
        if (!safe_read_u64(res + RES_PATH, path_ptr) || path_ptr == 0) return true;
        if (path_matches_at((uintptr_t)path_ptr, target.c_str(), target.size())) found.push_back(res);
        return true;
    });
    return found;
}

uint32_t ResourceCache::ext_crc(const std::wstring& ext) {
    static const auto table = [] {
        std::vector<uint32_t> t(256);
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            t[i] = c;
        }
        return t;
    }();
    uint32_t crc = 0xFFFFFFFFu;
    for (const wchar_t ch : ext) {
        for (const uint8_t b : {(uint8_t)(ch & 0xFF), (uint8_t)(ch >> 8)}) crc = (crc >> 8) ^ table[(crc ^ b) & 0xFF];
    }
    return crc;
}

std::string ResourceCache::resource_type_for_ext(const std::wstring& ext) {
    const auto rm = manager();
    if (rm == 0 || ext.empty()) return {};
    std::wstring e = ext;
    for (auto& c : e) c = (wchar_t)std::towlower(c);
    const auto crc = ext_crc(e);
    uint64_t head = 0;
    if (!safe_read_u64(rm + RM_TYPE_MAP, head) || head == 0) return {};
    auto node = map_parent((uintptr_t)head);
    // Same lower_bound as the engine (u32 key at node +0x20): when key >= crc, remember it and go left, otherwise go right
    uintptr_t best = 0;
    for (uint64_t steps = 0; node != 0 && !map_isnil(node) && steps < 64; ++steps) {
        uint64_t key = 0;
        if (!safe_read_u64(node + MAP_KEY, key)) return {};
        if ((uint32_t)key >= crc) {
            best = node;
            node = map_left(node);
        } else {
            node = map_right(node);
        }
    }
    uint64_t key = 0, type = 0;
    if (best == 0 || !safe_read_u64(best + MAP_KEY, key) || (uint32_t)key != crc || !safe_read_u64(best + MAP_VALUE, type)) return {};
    return type_name_of((uintptr_t)type);
}

std::vector<std::pair<uint32_t, std::string>> ResourceCache::resource_types() {
    std::vector<std::pair<uint32_t, std::string>> out{};
    const auto rm = manager();
    uint64_t head = 0, size = 0;
    if (rm == 0 || !safe_read_u64(rm + RM_TYPE_MAP, head) || head == 0 || !safe_read_u64(rm + RM_TYPE_MAP_SIZE, size) || size > MAX_TYPE_ENTRIES) {
        return out;
    }
    auto node = map_left((uintptr_t)head);
    for (uint64_t steps = 0; node != 0 && node != (uintptr_t)head && !map_isnil(node) && steps < size + 16; ++steps) {
        uint64_t key = 0, type = 0;
        if (!safe_read_u64(node + MAP_KEY, key) || !safe_read_u64(node + MAP_VALUE, type)) break;
        out.emplace_back((uint32_t)key, type_name_of((uintptr_t)type));
        node = map_next(node);
    }
    return out;
}

bool ResourceCache::listed(uintptr_t resource) {
    const auto rm = manager();
    uint64_t key = 0;
    if (rm == 0 || resource == 0 || !safe_read_u64(resource + RES_KEY, key)) return false;
    SharedLock lock{rm};
    return first_with_key(rm, key) == resource;
}

namespace {
// Engine pieces taken from release (RE4R 0x39F7400; see resource_cache.hpp). Located by the signature of its start; offsets and call targets are read from its machine code
struct EngineRelease {
    using ExtractFn = uintptr_t (*)(uintptr_t map, uintptr_t node);          // std::_Tree::_Extract: unlinks and rebalances, --size, returns the node
    using PoolAllocFn = uint64_t* (*)(uintptr_t pool);                       // Takes a {next, value} node for the destroy queue
    uintptr_t release{};
    ExtractFn extract{};
    PoolAllocFn pool_alloc{};
    uint32_t destroy_slot{}; // Resource vtable slot (byte offset) for inline destruction when there is no resource thread
    std::string error{};
};

std::vector<uintptr_t> scan_pattern(uintptr_t start, size_t size, const std::vector<int>& pat, size_t limit) {
    std::vector<uintptr_t> out{};
    if (size < pat.size()) return out;
    const auto p = (const uint8_t*)start;
    for (size_t i = 0; i + pat.size() <= size && out.size() < limit; ++i) {
        size_t k = 0;
        for (; k < pat.size(); ++k) {
            if (pat[k] >= 0 && p[i + k] != (uint8_t)pat[k]) break;
        }
        if (k == pat.size()) out.push_back(start + i);
    }
    return out;
}

std::vector<int> parse_pattern(const char* text) {
    std::vector<int> pat{};
    for (const char* s = text; *s;) {
        if (*s == ' ') {
            ++s;
        } else if (*s == '?') {
            pat.push_back(-1);
            while (*s == '?') ++s;
        } else {
            pat.push_back((int)strtoul(s, nullptr, 16));
            s += 2;
        }
    }
    return pat;
}

uintptr_t rel32_target(uintptr_t call) {
    return call + 5 + (intptr_t) * (const int32_t*)(call + 1);
}

const EngineRelease& engine_release() {
    static const EngineRelease q = [] {
        EngineRelease r{};
        const auto base = (uintptr_t)GetModuleHandleW(nullptr);
        const auto nt = (PIMAGE_NT_HEADERS)(base + ((PIMAGE_DOS_HEADER)base)->e_lfanew);
        // Start of release(manager, resource): mov r11,rsp; push rbp/rsi/rdi; sub rsp,70h; key = [rdx+30h]; ...; lock xadd [rdx+28h],eax(-1); cmp eax,1
        const auto head = parse_pattern("4C 8B DC 55 56 57 48 83 EC 70 48 8B 42 30 48 8B F2 48 89 44 24 20 48 8B F9 40 32 ED 90 "
                                        "F0 41 FF 43 10 90 B8 FF FF FF FF F0 0F C1 42 28 83 F8 01");
        std::vector<uintptr_t> found{};
        auto section = IMAGE_FIRST_SECTION(nt);
        for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
            if ((section->Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0) continue;
            auto hits = scan_pattern(base + section->VirtualAddress, section->Misc.VirtualSize, head, 4);
            found.insert(found.end(), hits.begin(), hits.end());
        }
        if (found.size() != 1) {
            r.error = "resource release function signature matched " + std::to_string(found.size()) + " times";
            return r;
        }
        const auto fn = found[0];
        r.release = fn;
        // mov rcx,r8 (the cache map); call _Extract; mov rcx,rax; call free; mov bpl,1; lea rcx,[rdi+410h]
        const auto extract_at = scan_pattern(fn, 0x400, parse_pattern("49 8B C8 E8 ?? ?? ?? ?? 48 8B C8 E8 ?? ?? ?? ?? 40 B5 01 48 8D 8F 10 04 00 00"), 2);
        // lea rcx,[rdi+0A8h]; call pool_alloc; mov r10,rax; test rax,rax
        const auto pool_at = scan_pattern(fn, 0x400, parse_pattern("48 8D 8F A8 00 00 00 E8 ?? ?? ?? ?? 4C 8B D0 48 85 C0"), 2);
        // mov rax,[rsi]; mov edx,1; mov rcx,rsi; call [rax+slot]  (inline destruction)
        const auto destroy_at = scan_pattern(fn, 0x400, parse_pattern("48 8B 06 BA 01 00 00 00 48 8B CE FF 50"), 2);
        if (extract_at.size() != 1 || pool_at.size() != 1 || destroy_at.size() != 1) {
            r.error = "tree erase / destroy queue code not found in the resource release function";
            return r;
        }
        r.extract = (EngineRelease::ExtractFn)rel32_target(extract_at[0] + 3);
        r.pool_alloc = (EngineRelease::PoolAllocFn)rel32_target(pool_at[0] + 7);
        r.destroy_slot = *(const uint8_t*)(destroy_at[0] + 13);
        return r;
    }();
    return q;
}

DWORD call_extract(EngineRelease::ExtractFn fn, uintptr_t map, uintptr_t node, uintptr_t& out) {
    __try {
        out = fn(map, node);
        return 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode();
    }
}

DWORD call_pool_alloc(EngineRelease::PoolAllocFn fn, uintptr_t pool, uint64_t*& out) {
    __try {
        out = fn(pool);
        return 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode();
    }
}

DWORD call_destroy(uintptr_t res, uint32_t slot) {
    __try {
        const auto vt = *(uintptr_t*)res;
        const auto f = *(void (**)(uintptr_t, uint32_t))(vt + slot);
        f(res, 1);
        return 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode();
    }
}

inline uint64_t tagged(uint64_t ptr, uint64_t old) {
    return (ptr & PTR_MASK) | ((uint64_t)(uint16_t)((old >> 48) + 1) << 48);
}

// Same enqueue as release: Michael-Scott queue whose tail is RM+0x68, tagged 48-bit pointers
void enqueue_destroy(uintptr_t rm, uint64_t* node) {
    const auto tail_p = (volatile LONG64*)(rm + RM_QUEUE_TAIL);
    for (;;) {
        const auto t = (uint64_t)*tail_p;
        const auto tn = (volatile LONG64*)(t & PTR_MASK);
        const auto nx = (uint64_t)*tn;
        if ((uint64_t)*tail_p != t) continue;
        if ((nx & PTR_MASK) != 0) {
            InterlockedCompareExchange64(tail_p, (LONG64)tagged(nx, t), (LONG64)t); // Help the tail forward
            continue;
        }
        if ((uint64_t)InterlockedCompareExchange64(tn, (LONG64)tagged((uint64_t)node, nx), (LONG64)nx) != nx) continue;
        InterlockedCompareExchange64(tail_p, (LONG64)tagged((uint64_t)node, t), (LONG64)t);
        return;
    }
}
}

bool ResourceCache::evict(uintptr_t resource) {
    const auto rm = manager();
    const auto& q = engine_release();
    if (rm == 0 || resource == 0 || q.extract == nullptr) return false;
    uint64_t key = 0;
    if (!safe_read_u64(resource + RES_KEY, key)) return false;
    ExclusiveLock lock{rm};
    const auto node = find_node(rm, key);
    uint64_t res = 0;
    if (node == 0 || !safe_read_u64(node + MAP_VALUE, res) || (uintptr_t)res != resource) return false;
    uintptr_t out = 0;
    if (call_extract(q.extract, rm + RM_MAP, node, out) != 0 || out != node) return false;
    // Node memory (0x30 bytes) is not returned, to avoid mismatching the engine allocator; each reload leaks one node
    *(uintptr_t*)(node + MAP_VALUE) = 0;
    return true;
}

bool ResourceCache::check_layout(std::string& report) {
    const auto rm = manager();
    if (rm == 0) {
        report = "ResourceManager singleton is null";
        return false;
    }
    std::vector<std::string> problems{};
    // (1) release machine code: the start signature already contains mov rax,[rdx+30h] (key) and lock xadd [rdx+28h] (reference count); check the other immediates
    const auto& q = engine_release();
    std::string code{};
    if (q.release != 0) {
        const std::pair<const char*, const char*> literals[] = {
            {"48 81 C1 10 04 00 00", "cache lock +0x410"},       {"4C 8D 87 48 0C 00 00", "cache tree +0xC48"},
            {"48 8D 8F A8 00 00 00", "destroy queue node pool +0xA8"}, {"4C 8B 4F 68", "destroy queue tail +0x68"},
            {"48 8B 8F 40 04 00 00", "resource thread event +0x440"},  {"8B 87 E8 03 00 00", "resource thread id +0x3E8"},
            {"48 39 71 28", "node value +0x28"},                  {"48 3B 51 20", "node key +0x20"},
        };
        for (const auto& [pat, what] : literals) {
            if (scan_pattern(q.release, 0x400, parse_pattern(pat), 1).empty()) problems.push_back(std::string{"release lacks "} + what);
        }
        code = q.error.empty() ? "release machine code checked" : "release machine code checked, " + q.error;
        if (!q.error.empty()) problems.push_back(q.error);
    } else {
        code = "release not located (" + q.error + ")";
        problems.push_back(code);
    }
    // (2) Sample the cache tree: in-order keys strictly increasing, resource +0x30 key equals the node's, reference count plausible, path readable, load flag 0/1
    uint32_t total = 0, bad_order = 0, bad_key = 0, bad_refs = 0, bad_path = 0, bad_ready = 0, key_match = 0;
    uint64_t size = 0;
    {
        SharedLock lock{rm};
        safe_read_u64(rm + RM_SIZE, size);
        uint64_t prev = 0;
        bool first = true;
        walk_nodes(rm, [&](uintptr_t node, uintptr_t res) {
            uint64_t key = 0, rkey = 0, refs = 0, ready = 0, path = 0;
            ++total;
            if (!safe_read_u64(node + MAP_KEY, key) || (!first && key <= prev)) ++bad_order;
            first = false;
            prev = key;
            if (!safe_read_u64(res + RES_KEY, rkey) || rkey != key) ++bad_key;
            if (!safe_read_u64(res + RES_REFCOUNT, refs) || (int32_t)(uint32_t)refs < 0 || (int32_t)(uint32_t)refs > (1 << 24)) ++bad_refs;
            if (!safe_read_u64(res + RES_READY, ready) || (ready & 0xFF) > 1) ++bad_ready;
            wchar_t buf[MAX_PATH_CHARS];
            const auto len = safe_read_u64(res + RES_PATH, path) && path != 0 ? safe_read_wstr((uintptr_t)path, buf, MAX_PATH_CHARS) : 0;
            bool printable = len >= 3;
            for (size_t i = 0; printable && i < len; ++i) printable = buf[i] >= 0x20;
            if (!printable) ++bad_path;
            if (printable && path_key(buf, len) == key) ++key_match;
            return total < 4096;
        });
    }
    const auto ratio_bad = [&](uint32_t n) { return total == 0 || n * 50 > total; }; // More than 2% inconsistent means failure
    if (total < 32) problems.push_back("cache tree has only " + std::to_string(total) + " entries, not enough samples");
    if (bad_order > 0) problems.push_back("cache tree keys out of order " + std::to_string(bad_order) + "/" + std::to_string(total));
    if (ratio_bad(bad_key)) problems.push_back("resource +0x30 key does not match node " + std::to_string(bad_key) + "/" + std::to_string(total));
    if (ratio_bad(bad_refs)) problems.push_back("resource +0x28 reference count abnormal " + std::to_string(bad_refs) + "/" + std::to_string(total));
    if (ratio_bad(bad_path)) problems.push_back("resource +0x08 path unreadable " + std::to_string(bad_path) + "/" + std::to_string(total));
    if (ratio_bad(bad_ready)) problems.push_back("resource +0x38 load flag abnormal " + std::to_string(bad_ready) + "/" + std::to_string(total));
    if (total < 4096 && total != size) problems.push_back("walked " + std::to_string(total) + " nodes but the tree counts " + std::to_string(size));
    // A failed key algorithm check does not affect the plugin; path lookups just always walk the tree
    g_key_lookup_ok = problems.empty() && total > 0 && key_match * 10 >= total * 8;
    const auto key_note = ", keys computed from paths match " + std::to_string(key_match) + "/" + std::to_string(total) + (g_key_lookup_ok ? "" : ", too few: lookups by path fall back to walking the tree");
    if (problems.empty()) {
        report = "Resource objects and cache tree: passed (" + code + ", " + std::to_string(size) + " entries, sampled " + std::to_string(total) + key_note + ")";
        return true;
    }
    report = "Resource objects and cache tree: FAILED (" + code + "): ";
    for (size_t i = 0; i < problems.size(); ++i) report += (i ? "; " : "") + problems[i];
    return false;
}

bool ResourceCache::destroy_supported(std::string* err) {
    const auto& q = engine_release();
    if (err != nullptr) *err = q.error;
    return q.error.empty();
}

bool ResourceCache::destroy_unlisted(uintptr_t resource) {
    const auto& q = engine_release();
    const auto rm = manager();
    if (!q.error.empty() || rm == 0 || resource == 0) return false;
    if (listed(resource)) return false;
    // Atomically drop to zero only when the caller holds the last reference; if someone adds a reference meanwhile (CAS fails), do not destroy
    if (InterlockedCompareExchange((volatile LONG*)(resource + RES_REFCOUNT), 0, 1) != 1) return false;
    // As release: no resource thread -> destroy inline; otherwise queue it for the resource thread and wake it
    if (*(volatile int32_t*)(rm + RM_RESOURCE_THREAD) < 0) {
        call_destroy(resource, q.destroy_slot);
        return true;
    }
    uint64_t* node = nullptr;
    if (call_pool_alloc(q.pool_alloc, rm + RM_QUEUE_POOL, node) == 0 && node != nullptr) {
        node[0] = 1ull << 48; // next = null, tag 1 (as release writes it)
        node[1] = resource;
        enqueue_destroy(rm, node);
    }
    SetEvent(*(HANDLE*)(rm + RM_EVENT));
    return true; // Already at zero: the reference cannot be restored even if the node could not be allocated
}

bool ResourceCache::replace(uintptr_t from, uintptr_t to) {
    const auto rm = manager();
    if (rm == 0 || from == 0 || to == 0) return false;
    uint64_t kf = 0, kt = 0;
    if (!safe_read_u64(from + RES_KEY, kf) || !safe_read_u64(to + RES_KEY, kt) || kf != kt) return false;
    ExclusiveLock lock{rm};
    const auto node = find_node(rm, kf);
    uint64_t res = 0;
    if (node == 0 || !safe_read_u64(node + MAP_VALUE, res) || (uintptr_t)res != from) return false;
    *(volatile uintptr_t*)(node + MAP_VALUE) = to;
    return true;
}

}
