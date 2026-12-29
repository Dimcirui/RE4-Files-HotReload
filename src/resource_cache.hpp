#pragma once
// Access to the via.ResourceManager resource cache of RE4R (Resident Evil 4 remake)
//
// Ported from MHWS-Files-HotReload, whose MHWilds cache is a chained hash table. RE4R keeps its cache in an MSVC std::map
// (red-black tree); layout read from re4.exe (2026-12-02 build on disk, RVAs below) and from live memory (probe-skill/05):
//
// ResourceManager layout (RE4R):
//   +0x068  u64                tail of the pending-destroy queue (Michael-Scott queue, 48-bit pointer + 16-bit tag)
//   +0x0A8  node pool          queue nodes {u64 next, Resource*} come from this pool (engine allocator function)
//   +0x3E8  int32              resource thread id (negative: no resource thread, release destroys inline)
//   +0x410  CRITICAL_SECTION   cache lock (EnterCriticalSection / LeaveCriticalSection)
//   +0x440  HANDLE             event that wakes the resource thread (SetEvent)
//   +0xC48  std::map<u64, Resource*>  cache: head node pointer, +0xC50 element count
//   +0xC58  std::map<u32, REType*>    extension CRC32 -> resource type, +0xC60 element count
// Tree node: +0x00 left, +0x08 parent, +0x10 right, +0x18 color, +0x19 isnil, +0x20 key, +0x28 value
// Resource layout (same as MHWilds):
//   +0x08  wchar_t* path (without the natives/STM/ prefix and version number)
//   +0x28  int32 reference count
//   +0x30  uint64 key (same as the node key)
//   +0x38  uint8 load-complete flag, +0x39 uint8 second stage (render resource) complete
//
// Engine functions (re4.exe RVAs on the 2026-12-02 build; located at runtime by signature, never by address):
//   create_resource  0x39EF530 (manager, REType*, path)
//   release          0x39F7400 (manager, Resource*): lock xadd [res+28h],-1; when it reaches 0, under the lock, erase the node only if the node
//                    with this key points to the resource itself (_Extract 0x39EB9F0 + free), then push the resource onto the destroy queue
//                    (pool alloc 0x39C9510, MS-queue enqueue at +0x68, SetEvent [+0x440]); if the node is missing or points to another resource it just returns,
//                    leaving the resource at zero references forever. Same rule as MHWilds, so the plugin keeps the last reference of old resources it
//                    replaced and destroys them with destroy_unlisted once that is the only one left.

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace hr {

struct ResourceEntry {
    uintptr_t resource{};
    uint64_t key{};
    uint64_t node_key{}; // Key in the cache node (filled in by list)
    bool ready{};
    std::wstring path{};
};

class ResourceCache {
public:
    static bool validate(std::string& err);
    // Verify the hard-coded structure offsets of this file at startup: (1) offset immediates in the engine's release machine code;
    // (2) sampled nodes and resources of the cache tree must be self-consistent. Writes the verdict to report; returns false on failure
    static bool check_layout(std::string& report);
    static uintptr_t manager();

    // Returns every resource whose path contains filter (case-insensitive); returns all if filter is empty
    // When vtables is non-empty, list only resources whose vtable is in it
    static std::vector<ResourceEntry> list(const std::wstring& filter, size_t limit, const std::vector<uintptr_t>& vtables = {});
    // Exact path match (case-insensitive, '\\' treated as '/'). First compute the cache key from the path as is and look it up in the tree; if not found, walk the whole cache
    static uintptr_t find(const std::wstring& path);
    // Look up several paths (same rules as find); returns normalized path -> resource; unloaded paths are absent from the result
    static std::unordered_map<std::wstring, uintptr_t> find_many(const std::vector<std::wstring>& paths);
    // Whether the engine-memory path string str (wchar_t*) equals normalized after normalization (compared in place, no copy)
    static bool path_matches(uintptr_t str, const std::wstring& normalized);
    // The same path may have several entries (different keys, e.g. per-material texture copies). Returns all matching entries
    // When vtable is non-zero only resources with that vtable are considered
    static std::vector<uintptr_t> find_all(const std::wstring& path, uintptr_t vtable = 0);
    // Remove the resource from the cache; a later create_resource for the same path creates a new resource and reads it from disk
    static bool evict(uintptr_t resource);
    // Repoint the cache node pointing to from so it points to to (both must have the same key)
    static bool replace(uintptr_t from, uintptr_t to);

    // Same test as the engine's release: the node with this resource's key points to this resource
    static bool listed(uintptr_t resource);
    // Destroy a resource that is not in the cache and whose only remaining reference is the caller's: count 1 -> 0 (CAS), then, as the engine's release does,
    // push it onto the destroy queue and wake the resource thread. Returns false if the engine functions were not located, the resource is in the cache, or the count is not 1
    static bool destroy_unlisted(uintptr_t resource);
    // Whether the destroy queue has been located (the reason for failure is written to err)
    static bool destroy_supported(std::string* err = nullptr);

    static bool read_entry(uintptr_t resource, ResourceEntry& out);
    static std::wstring normalize(std::wstring path);

    // The engine's extension -> resource type table (RM+0xC58 std::map<uint32 extension CRC32, REType*>; create_resource looks it up):
    // CRC32 over the UTF-16LE bytes of the extension (after the last '.'), initial value 0xFFFFFFFF, no final xor. Read-only lookup.
    // Returns the native resource type name (REType+0x20), or empty if not registered
    static std::string resource_type_for_ext(const std::wstring& ext);
    // Every entry of the table {extension CRC32, type name}
    static std::vector<std::pair<uint32_t, std::string>> resource_types();
    static uint32_t ext_crc(const std::wstring& ext);
};

}
