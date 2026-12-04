#pragma once

// Toward the level's lamps from the engine itself rather than from the frame's draws: a search of the game's memory
// for the world positions of lamps the level registry knows (the lamps the game has drawn), in the background.
//
// 1. Positions: every readable, committed, unmapped page (our own module and the rays' shared mapping left out) is
//    searched for three floats within Tolerance of a known lamp's position. Each place is logged with its region (the
//    module and RVA for an image).
// 2. Layout: around each place, floats equal to the lamp's radius, its inverse or its square, and three floats in the
//    proportions of its colour (linear or gamma), by their offset from the position. An offset that holds for several
//    lamps is the engine's light structure; the places that have it are the candidates.
// 3. Holders: the memory is searched again for pointers up to 1 KB below a candidate's position. The most common
//    distance is where the object starts. Pointers at that distance are sorted into links inside other lamp objects (an
//    intrusive list, by offset), runs at a fixed stride (an array of lamps) and lone ones (a list head or an owner).
// 4. Roots: pointers to the arrays' first elements and to the lone holders, with the module and RVA where they sit in
//    an image: a static path to the engine's lamp list.
//
// Logged as status stage=light-scan-* lines to the plugin's log. Several seconds of one core at below-normal priority.

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <new>
#include <set>
#include <string>
#include <vector>

namespace light_scan {

// Everything the search keeps (chunks read, places found, pointers) lives in one reservation the search leaves out:
// otherwise its own copies of positions and addresses would be found as the engine's
struct Arena {
    std::uint8_t* base = nullptr;
    std::size_t used = 0, committed = 0;
    static constexpr std::size_t Reserved = 48u << 20;
};
inline Arena arena;

inline void* ArenaAllocate(std::size_t bytes)
{
    if (!arena.base) {
        arena.base = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, Arena::Reserved, MEM_RESERVE, PAGE_NOACCESS));
        if (!arena.base) throw std::bad_alloc();
    }
    const std::size_t start = (arena.used + 15) & ~std::size_t(15);
    if (bytes > Arena::Reserved - start) throw std::bad_alloc();
    const std::size_t end = start + bytes;
    if (end > arena.committed) {
        const std::size_t commit = std::min(Arena::Reserved, (end + 0xFFFF) & ~std::size_t(0xFFFF));
        if (!VirtualAlloc(arena.base + arena.committed, commit - arena.committed, MEM_COMMIT, PAGE_READWRITE)) throw std::bad_alloc();
        arena.committed = commit;
    }
    arena.used = end;
    return arena.base + start;
}

template <class T>
struct ArenaAllocator {
    using value_type = T;
    ArenaAllocator() = default;
    template <class U>
    ArenaAllocator(const ArenaAllocator<U>&) {}
    T* allocate(std::size_t count) { return static_cast<T*>(ArenaAllocate(count * sizeof(T))); }
    void deallocate(T*, std::size_t) {} // freed all at once when the next search starts
    template <class U>
    bool operator==(const ArenaAllocator<U>&) const { return true; }
    template <class U>
    bool operator!=(const ArenaAllocator<U>&) const { return false; }
};
template <class T>
using Vector = std::vector<T, ArenaAllocator<T>>;
template <class K>
using Set = std::set<K, std::less<K>, ArenaAllocator<K>>;
template <class K, class V>
using Map = std::map<K, V, std::less<K>, ArenaAllocator<std::pair<const K, V>>>;

// The search thread's stack, also left out, and the engine lamp reader's
inline std::uintptr_t scanStack = 0;
inline std::uintptr_t engineStack = 0;
// Whoever walks memory with the arena holds it: the search and the engine lamp reader's census
inline std::mutex arenaMutex;

struct Lamp {
    float position[3];
    float radius;
    float color[3];
    std::uint32_t type;
    float axes[2][3]; // a spot's projector rows 2 and 3 (world to texture), normalized: one of them is its direction
};

struct Range {
    std::uintptr_t begin, end;
};

using LogFunction = void (*)(const char* format, ...);

// [RayTracing] LightScan: run once by itself when the registry keeps enough lamps
inline bool autoScan = false;
inline bool autoDone = false;
// live rt-light-scan
inline std::atomic<bool> requested = false;
// 0 never run, 1 running, 2 done, 3 failed
inline std::atomic<int> state = 0;

constexpr float Tolerance = 0.5f;
constexpr std::size_t MaxHitsPerLamp = 48, MaxHits = 1500, MaxReferences = 20000, MaxCandidates = 256;
constexpr std::uintptr_t Window = 0x400; // bytes searched around a position, and the largest object start below it

struct Region {
    std::uintptr_t base, size, allocationBase;
    DWORD type, protect;
};

struct Hit {
    std::uintptr_t address;
    unsigned lamp;
    unsigned region;
};

inline std::uintptr_t OwnModule()
{
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&OwnModule), &module);
    return reinterpret_cast<std::uintptr_t>(module);
}

inline Vector<Region> Regions()
{
    Vector<Region> regions;
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    auto address = reinterpret_cast<std::uintptr_t>(info.lpMinimumApplicationAddress);
    const auto last = reinterpret_cast<std::uintptr_t>(info.lpMaximumApplicationAddress);
    const auto own = OwnModule();
    MEMORY_BASIC_INFORMATION memory{};
    while (address < last && VirtualQuery(reinterpret_cast<const void*>(address), &memory, sizeof(memory)) == sizeof(memory)) {
        const auto base = reinterpret_cast<std::uintptr_t>(memory.BaseAddress);
        const auto next = base + memory.RegionSize;
        if (next <= address) break;
        address = next;
        if (memory.State != MEM_COMMIT || memory.Type == MEM_MAPPED) continue;
        if (memory.Protect & (PAGE_GUARD | PAGE_NOCACHE | PAGE_WRITECOMBINE)) continue;
        const DWORD access = memory.Protect & 0xff;
        if (access != PAGE_READONLY && access != PAGE_READWRITE && access != PAGE_WRITECOPY && access != PAGE_EXECUTE_READ &&
            access != PAGE_EXECUTE_READWRITE && access != PAGE_EXECUTE_WRITECOPY) continue;
        const auto allocation = reinterpret_cast<std::uintptr_t>(memory.AllocationBase);
        if ((own && allocation == own) || allocation == reinterpret_cast<std::uintptr_t>(arena.base) ||
            (scanStack && allocation == scanStack) || (engineStack && allocation == engineStack)) continue;
        regions.push_back({base, memory.RegionSize, allocation, memory.Type, memory.Protect});
    }
    return regions;
}

// Reads what is still there; false where a page went meanwhile
inline bool Read(std::uintptr_t address, void* target, std::size_t bytes)
{
    SIZE_T read = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(address), target, bytes, &read) && read == bytes;
}

// visit(address of words[0], words, count): each region in chunks, with 12 bytes past the chunk where the region goes on
// (a float3 that straddles two chunks), of which only the first `count` words are the chunk's own
template <class Visit>
void Walk(const Vector<Region>& regions, Visit&& visit, bool imagesOnly = false)
{
    constexpr std::size_t Chunk = 1u << 20;
    Vector<std::uint32_t> words(Chunk / 4 + 4);
    for (unsigned r = 0; r < regions.size(); ++r) {
        const auto& region = regions[r];
        if (imagesOnly && region.type != MEM_IMAGE) continue;
        for (std::uintptr_t offset = 0; offset < region.size; offset += Chunk) {
            const std::size_t own = std::min<std::uintptr_t>(Chunk, region.size - offset);
            const std::size_t extra = std::min<std::uintptr_t>(12, region.size - offset - own);
            if (!Read(region.base + offset, words.data(), own + extra)) continue;
            visit(region.base + offset, words.data(), own / 4, (own + extra) / 4, r);
        }
    }
}

inline float AsFloat(std::uint32_t word)
{
    float value;
    std::memcpy(&value, &word, 4);
    return value;
}

inline std::string Where(const Vector<Region>& regions, std::uintptr_t address, unsigned region)
{
    char text[200];
    const auto& r = regions[region];
    if (r.type == MEM_IMAGE) {
        char path[MAX_PATH]{};
        GetModuleFileNameA(reinterpret_cast<HMODULE>(r.allocationBase), path, MAX_PATH);
        const char* name = std::strrchr(path, '\\');
        std::snprintf(text, sizeof(text), "image:%s+0x%X", name ? name + 1 : path, unsigned(address - r.allocationBase));
    } else {
        std::snprintf(text, sizeof(text), "%s:alloc=0x%08X+0x%X protect=0x%X", r.type == MEM_PRIVATE ? "private" : "other",
            unsigned(r.allocationBase), unsigned(address - r.allocationBase), unsigned(r.protect));
    }
    return text;
}

inline unsigned RegionOf(const Vector<Region>& regions, std::uintptr_t address)
{
    const auto found = std::upper_bound(regions.begin(), regions.end(), address,
        [](std::uintptr_t value, const Region& region) { return value < region.base; });
    if (found == regions.begin()) return unsigned(-1);
    const auto& region = *std::prev(found);
    return address < region.base + region.size ? unsigned(std::prev(found) - regions.begin()) : unsigned(-1);
}

// The three floats at `at` in the proportions of `color` (any scale), with some brightness
inline bool SameHue(const float* at, const float* color)
{
    const float peak = std::max({color[0], color[1], color[2]});
    const float valuePeak = std::max({at[0], at[1], at[2]});
    if (!(peak > 0) || !(valuePeak > 1e-3f) || !std::isfinite(valuePeak) || valuePeak > 1e5f) return false;
    for (unsigned i = 0; i < 3; ++i)
        if (!(at[i] >= 0) || std::abs(at[i] / valuePeak - color[i] / peak) > 0.03f) return false;
    return true;
}

inline void Run(const std::vector<Lamp>& lamps, const std::vector<Range>& exclude, LogFunction log)
{
    const auto started = GetTickCount64();
    const auto regions = Regions();
    std::uintptr_t total = 0;
    for (const auto& region : regions) total += region.size;
    log("status stage=light-scan-start lamps=%zu regions=%zu mb=%.1f", lamps.size(), regions.size(), double(total) / 1048576.0);
    for (unsigned i = 0; i < lamps.size(); ++i) {
        const auto& lamp = lamps[i];
        log("status stage=light-scan-lamp index=%u type=%u position=%.3f,%.3f,%.3f radius=%.3f color=%.3f,%.3f,%.3f "
            "axis2=%.3f,%.3f,%.3f axis3=%.3f,%.3f,%.3f", i, lamp.type, lamp.position[0], lamp.position[1], lamp.position[2],
            lamp.radius, lamp.color[0], lamp.color[1], lamp.color[2], lamp.axes[0][0], lamp.axes[0][1], lamp.axes[0][2],
            lamp.axes[1][0], lamp.axes[1][1], lamp.axes[1][2]);
    }
    const auto excluded = [&](std::uintptr_t address) {
        return std::any_of(exclude.begin(), exclude.end(), [&](const Range& range) { return address >= range.begin && address < range.end; });
    };

    // 1. Positions
    Vector<unsigned> byX(lamps.size());
    for (unsigned i = 0; i < byX.size(); ++i) byX[i] = i;
    std::sort(byX.begin(), byX.end(), [&](unsigned a, unsigned b) { return lamps[a].position[0] < lamps[b].position[0]; });
    Vector<float> xs(byX.size());
    for (unsigned i = 0; i < byX.size(); ++i) xs[i] = lamps[byX[i]].position[0];
    const float lowX = xs.front() - Tolerance, highX = xs.back() + Tolerance;
    Vector<Hit> hits;
    Vector<unsigned> perLamp(lamps.size());
    Walk(regions, [&](std::uintptr_t base, const std::uint32_t* words, std::size_t count, std::size_t available, unsigned region) {
        for (std::size_t i = 0; i < count && i + 2 < available; ++i) {
            const float x = AsFloat(words[i]);
            if (!(x >= lowX && x <= highX)) continue;
            const float y = AsFloat(words[i + 1]), z = AsFloat(words[i + 2]);
            for (auto at = std::lower_bound(xs.begin(), xs.end(), x - Tolerance); at != xs.end() && *at <= x + Tolerance; ++at) {
                const unsigned lamp = byX[std::size_t(at - xs.begin())];
                if (std::abs(lamps[lamp].position[1] - y) > Tolerance || std::abs(lamps[lamp].position[2] - z) > Tolerance) continue;
                const auto address = base + i * 4;
                if (perLamp[lamp] >= MaxHitsPerLamp || hits.size() >= MaxHits || excluded(address)) continue;
                ++perLamp[lamp];
                hits.push_back({address, lamp, region});
            }
        }
    });
    unsigned found = 0;
    for (auto count : perLamp) found += count != 0;
    log("status stage=light-scan-positions hits=%zu lamps_found=%u of=%zu ms=%llu", hits.size(), found, lamps.size(),
        (unsigned long long)(GetTickCount64() - started));
    for (std::size_t i = 0; i < hits.size(); ++i)
        log("status stage=light-scan-hit index=%zu lamp=%u address=0x%08X where=%s", i, hits[i].lamp, unsigned(hits[i].address),
            Where(regions, hits[i].address, hits[i].region).c_str());
    if (hits.empty()) {
        log("status stage=light-scan-done result=no_positions");
        return;
    }

    // 2. Layout: (kind, offset from the position) -> lamps, and which hits have it
    static const char* const kinds[] = {"radius", "inverse_radius", "radius_squared", "color", "color_gamma"};
    Map<std::pair<unsigned, int>, Set<unsigned>> layout;
    Map<std::pair<unsigned, int>, Vector<std::size_t>> layoutHits;
    // Pointers into an image (a class's vtable, a static) at an offset from the position: (offset, value) -> lamps
    Map<std::pair<int, std::uint32_t>, Set<unsigned>> imagePointers;
    Vector<float> window(Window * 2 / 4);
    for (std::size_t h = 0; h < hits.size(); ++h) {
        const auto& hit = hits[h];
        if (hit.address < Window || !Read(hit.address - Window, window.data(), Window * 2)) continue;
        const auto& lamp = lamps[hit.lamp];
        const float targets[3] = {lamp.radius, 1.0f / lamp.radius, lamp.radius * lamp.radius};
        float gamma[3];
        for (unsigned c = 0; c < 3; ++c) gamma[c] = std::pow(std::max(lamp.color[c], 0.0f), 1.0f / 2.2f);
        const float low = std::min({lamp.color[0], lamp.color[1], lamp.color[2]});
        const float high = std::max({lamp.color[0], lamp.color[1], lamp.color[2]});
        const bool tinted = high > 0 && high > low * 1.1f;
        for (std::size_t w = 0; w < window.size(); ++w) {
            const int offset = int(w * 4) - int(Window);
            if (offset >= 0 && offset < 12) continue; // the position itself
            const float value = window[w];
            std::uint32_t word;
            std::memcpy(&word, &window[w], 4);
            if (word >= 0x10000 && !(word & 3)) {
                const auto region = RegionOf(regions, word);
                if (region != unsigned(-1) && regions[region].type == MEM_IMAGE) imagePointers[{offset, word}].insert(hit.lamp);
            }
            for (unsigned k = 0; k < 3; ++k)
                if (std::abs(value - targets[k]) <= std::abs(targets[k]) * 0.005f) {
                    layout[{k, offset}].insert(hit.lamp);
                    layoutHits[{k, offset}].push_back(h);
                }
            if (tinted && w + 2 < window.size()) {
                if (SameHue(&window[w], lamp.color)) {
                    layout[{3, offset}].insert(hit.lamp);
                    layoutHits[{3, offset}].push_back(h);
                } else if (SameHue(&window[w], gamma)) {
                    layout[{4, offset}].insert(hit.lamp);
                    layoutHits[{4, offset}].push_back(h);
                }
            }
        }
    }
    Vector<std::pair<std::size_t, std::pair<unsigned, int>>> ranked;
    for (const auto& [key, lampSet] : layout)
        if (lampSet.size() >= 2) ranked.push_back({lampSet.size(), key});
    std::sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (std::size_t i = 0; i < std::min<std::size_t>(ranked.size(), 24); ++i)
        log("status stage=light-scan-layout field=%s offset=%d lamps=%zu hits=%zu", kinds[ranked[i].second.first],
            ranked[i].second.second, ranked[i].first, layoutHits[ranked[i].second].size());

    // A class: the same image pointer at the same offset from the position for many lamps. Every object in memory with
    // that pointer there is listed with its position and radius, the ones the registry knows matched: the engine's
    // whole set of lamps of the level, drawn or not
    Vector<std::pair<std::size_t, std::pair<int, std::uint32_t>>> classes;
    for (const auto& [key, lampSet] : imagePointers)
        if (lampSet.size() >= std::max<std::size_t>(3, lamps.size() / 4)) classes.push_back({lampSet.size(), key});
    std::sort(classes.begin(), classes.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (std::size_t i = 0; i < std::min<std::size_t>(classes.size(), 12); ++i) {
        const auto region = RegionOf(regions, classes[i].second.second);
        log("status stage=light-scan-image-pointer offset=%d value=0x%08X where=%s lamps=%zu", classes[i].second.first,
            unsigned(classes[i].second.second), Where(regions, classes[i].second.second, region).c_str(), classes[i].first);
    }
    for (std::size_t pick = 0; pick < std::min<std::size_t>(classes.size(), 3); ++pick) {
        const int offset = classes[pick].second.first;
        const std::uint32_t value = classes[pick].second.second;
        Vector<std::uintptr_t> objects; // their position's address
        Walk(regions, [&](std::uintptr_t base, const std::uint32_t* words, std::size_t count, std::size_t, unsigned) {
            for (std::size_t i = 0; i < count && objects.size() < 4096; ++i)
                if (words[i] == value && !excluded(base + i * 4)) objects.push_back(std::uintptr_t(std::intptr_t(base + i * 4) - offset));
        });
        // The radius's offset from the position, found on the objects the registry knows
        Map<int, unsigned> radiusOffsets;
        Vector<int> lampOf(objects.size(), -1);
        Vector<std::array<float, 3>> positions(objects.size());
        unsigned valid = 0;
        Set<unsigned> lampsMatched;
        for (std::size_t o = 0; o < objects.size(); ++o) {
            float position[3];
            if (objects[o] < Window || !Read(objects[o], position, sizeof(position)) || !std::isfinite(position[0]) ||
                !std::isfinite(position[1]) || !std::isfinite(position[2]) ||
                std::max({std::abs(position[0]), std::abs(position[1]), std::abs(position[2])}) > 1e6f) continue;
            ++valid;
            positions[o] = {position[0], position[1], position[2]};
            for (unsigned l = 0; l < lamps.size(); ++l)
                if (std::abs(lamps[l].position[0] - position[0]) <= Tolerance && std::abs(lamps[l].position[1] - position[1]) <= Tolerance &&
                    std::abs(lamps[l].position[2] - position[2]) <= Tolerance) {
                    lampOf[o] = int(l);
                    lampsMatched.insert(l);
                    if (!Read(objects[o] - Window, window.data(), Window * 2)) break;
                    for (std::size_t w = 0; w < window.size(); ++w)
                        if (std::abs(window[w] - lamps[l].radius) <= lamps[l].radius * 0.005f) ++radiusOffsets[int(w * 4) - int(Window)];
                    break;
                }
        }
        int radiusOffset = 0;
        unsigned radiusVotes = 0;
        for (const auto& [at, votes] : radiusOffsets)
            if (votes > radiusVotes) {
                radiusVotes = votes;
                radiusOffset = at;
            }
        log("status stage=light-scan-class offset=%d value=0x%08X objects=%zu valid=%u lamps_matched=%zu of=%zu radius_offset=%d "
            "radius_votes=%u", offset, unsigned(value), objects.size(), valid, lampsMatched.size(), lamps.size(), radiusOffset, radiusVotes);
        unsigned listed = 0, dumped = 0;
        for (std::size_t o = 0; o < objects.size() && listed < 300; ++o) {
            if (positions[o][0] == 0 && positions[o][1] == 0 && positions[o][2] == 0 && lampOf[o] < 0) continue;
            float radius = 0;
            if (radiusVotes) Read(std::uintptr_t(std::intptr_t(objects[o]) + radiusOffset), &radius, 4);
            const auto region = RegionOf(regions, objects[o]);
            log("status stage=light-scan-class-object class=%zu address=0x%08X position=%.2f,%.2f,%.2f radius=%.2f lamp=%d where=%s", pick,
                unsigned(objects[o]), positions[o][0], positions[o][1], positions[o][2], radius, lampOf[o],
                region == unsigned(-1) ? "?" : Where(regions, objects[o], region).c_str());
            ++listed;
            // A few whole objects around the position, for reading the other fields by eye
            if (dumped < 4) {
                std::uint32_t raw[96];
                if (Read(objects[o] - 0x100, raw, sizeof(raw))) {
                    for (unsigned part = 0; part < 2; ++part) {
                        char line[48 * 9 + 1];
                        for (unsigned w = 0; w < 48; ++w) std::snprintf(line + w * 9, 10, "%08X ", raw[part * 48 + w]);
                        log("status stage=light-scan-class-dump class=%zu address=0x%08X from=0x%08X words=%s", pick, unsigned(objects[o]),
                            unsigned(objects[o] - 0x100 + part * 192), line);
                    }
                    ++dumped;
                }
            }
        }
    }

    // The candidates: the hits with the best radius field (else every hit)
    Vector<std::size_t> candidates;
    for (const auto& entry : ranked)
        if (entry.second.first <= 1) {
            candidates = layoutHits[entry.second];
            log("status stage=light-scan-candidates field=%s offset=%d", kinds[entry.second.first], entry.second.second);
            break;
        }
    if (candidates.empty())
        for (std::size_t h = 0; h < hits.size(); ++h) candidates.push_back(h);
    std::sort(candidates.begin(), candidates.end());
    candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());
    if (candidates.size() > MaxCandidates) candidates.resize(MaxCandidates);
    for (auto h : candidates) {
        // The candidate's memory as words around the position, for reading the structure by eye
        std::uint32_t raw[48];
        if (hits[h].address < 64 || !Read(hits[h].address - 64, raw, sizeof(raw))) continue;
        char line[48 * 9 + 1];
        for (unsigned w = 0; w < 48; ++w) std::snprintf(line + w * 9, 10, "%08X ", raw[w]);
        log("status stage=light-scan-dump hit=%zu lamp=%u from=0x%08X words=%s", h, hits[h].lamp, unsigned(hits[h].address - 64), line);
    }

    // 3. Holders
    struct Target {
        std::uintptr_t begin, end; // pointers into [begin, end] count, end = the position
        std::size_t hit;
    };
    Vector<Target> targets;
    for (auto h : candidates) targets.push_back({hits[h].address - Window, hits[h].address, h});
    std::sort(targets.begin(), targets.end(), [](const Target& a, const Target& b) { return a.begin < b.begin; });
    struct Reference {
        std::uintptr_t location;
        std::size_t hit;
        std::uintptr_t delta; // the position's distance above the pointed-at address
    };
    Vector<Reference> references;
    const auto lowest = targets.front().begin;
    std::uintptr_t highest = 0;
    for (const auto& target : targets) highest = std::max(highest, target.end);
    Walk(regions, [&](std::uintptr_t base, const std::uint32_t* words, std::size_t count, std::size_t, unsigned) {
        for (std::size_t i = 0; i < count; ++i) {
            const std::uintptr_t value = words[i];
            if (value < lowest || value > highest || (value & 3)) continue;
            auto at = std::upper_bound(targets.begin(), targets.end(), value, [](std::uintptr_t v, const Target& t) { return v < t.begin; });
            // Windows are 1 KB wide: a pointer can land in a few overlapping ones
            for (unsigned back = 0; back < 4 && at != targets.begin(); ++back) {
                --at;
                const auto location = base + i * 4;
                // An object's pointers into itself (an empty list's links) hold nothing
                const auto own = hits[at->hit].address;
                if (value <= at->end && references.size() < MaxReferences && !excluded(location) &&
                    (location + Window < own || location > own + Window))
                    references.push_back({location, at->hit, own - value});
            }
        }
    });
    Map<std::uintptr_t, Set<unsigned>> deltas;
    for (const auto& reference : references) deltas[reference.delta].insert(hits[reference.hit].lamp);
    Vector<std::pair<std::size_t, std::uintptr_t>> rankedDeltas;
    for (const auto& [delta, lampSet] : deltas) rankedDeltas.push_back({lampSet.size(), delta});
    std::sort(rankedDeltas.begin(), rankedDeltas.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    log("status stage=light-scan-references count=%zu ms=%llu", references.size(), (unsigned long long)(GetTickCount64() - started));
    for (std::size_t i = 0; i < std::min<std::size_t>(rankedDeltas.size(), 12); ++i)
        log("status stage=light-scan-object-start position_offset=0x%X lamps=%zu", unsigned(rankedDeltas[i].second), rankedDeltas[i].first);
    if (rankedDeltas.empty()) {
        log("status stage=light-scan-done result=no_holders ms=%llu", (unsigned long long)(GetTickCount64() - started));
        return;
    }

    // Holders of the best object start: links inside other candidates, arrays, lone pointers
    Vector<std::uintptr_t> roots;
    for (std::size_t pick = 0; pick < std::min<std::size_t>(rankedDeltas.size(), 3); ++pick) {
        const auto delta = rankedDeltas[pick].second;
        Vector<std::pair<std::uintptr_t, std::size_t>> holders; // location, hit
        for (const auto& reference : references)
            if (reference.delta == delta) holders.push_back({reference.location, reference.hit});
        std::sort(holders.begin(), holders.end());
        Vector<std::uintptr_t> objects;
        for (auto h : candidates) objects.push_back(hits[h].address - delta);
        std::sort(objects.begin(), objects.end());
        Map<int, unsigned> links;
        Vector<bool> inObject(holders.size());
        for (std::size_t i = 0; i < holders.size(); ++i) {
            const auto location = holders[i].first;
            auto at = std::upper_bound(objects.begin(), objects.end(), location);
            if (at == objects.begin()) continue;
            const auto object = *std::prev(at);
            if (location - object < Window) {
                ++links[int(location - object)];
                inObject[i] = true;
            }
        }
        for (const auto& [offset, count] : links)
            if (count >= 2) log("status stage=light-scan-link object_start=0x%X field=0x%X count=%u", unsigned(delta), unsigned(offset), count);
        // Runs at a fixed stride (up to 64 bytes) of pointers to different lamps
        std::size_t runs = 0;
        for (std::size_t i = 0; i + 2 < holders.size() && runs < 16;) {
            if (inObject[i]) {
                ++i;
                continue;
            }
            const auto stride = holders[i + 1].first - holders[i].first;
            std::size_t j = i + 1;
            Set<unsigned> lampSet;
            lampSet.insert(hits[holders[i].second].lamp);
            if (stride > 0 && stride <= 64)
                while (j < holders.size() && holders[j].first - holders[j - 1].first == stride) lampSet.insert(hits[holders[j++].second].lamp);
            if (j - i >= 3 && lampSet.size() >= 2) {
                const auto region = RegionOf(regions, holders[i].first);
                log("status stage=light-scan-array object_start=0x%X first=0x%08X stride=%u count=%zu lamps=%zu where=%s", unsigned(delta),
                    unsigned(holders[i].first), unsigned(stride), j - i, lampSet.size(),
                    region == unsigned(-1) ? "?" : Where(regions, holders[i].first, region).c_str());
                roots.push_back(holders[i].first);
                ++runs;
                i = j;
            } else {
                ++i;
            }
        }
        unsigned lone = 0;
        for (std::size_t i = 0; i < holders.size() && lone < 32; ++i) {
            if (inObject[i]) continue;
            const auto region = RegionOf(regions, holders[i].first);
            log("status stage=light-scan-holder object_start=0x%X location=0x%08X lamp=%u where=%s", unsigned(delta),
                unsigned(holders[i].first), hits[holders[i].second].lamp,
                region == unsigned(-1) ? "?" : Where(regions, holders[i].first, region).c_str());
            if (lone++ < 8) roots.push_back(holders[i].first);
        }
    }

    // 4. Roots: who points at the arrays and lone holders (an owner's field, a static in an image); up to 64 bytes below
    std::sort(roots.begin(), roots.end());
    roots.erase(std::unique(roots.begin(), roots.end()), roots.end());
    if (roots.size() > 24) roots.resize(24);
    unsigned rootsFound = 0;
    if (!roots.empty()) {
        Walk(regions, [&](std::uintptr_t base, const std::uint32_t* words, std::size_t count, std::size_t, unsigned region) {
            for (std::size_t i = 0; i < count && rootsFound < 200; ++i) {
                const std::uintptr_t value = words[i];
                auto at = std::lower_bound(roots.begin(), roots.end(), value);
                if (at == roots.end() || *at - value > 64) continue;
                const auto location = base + i * 4;
                if (excluded(location)) continue;
                ++rootsFound;
                log("status stage=light-scan-root target=0x%08X below=%u location=0x%08X where=%s", unsigned(*at), unsigned(*at - value),
                    unsigned(location), Where(regions, location, region).c_str());
            }
        });
    }
    log("status stage=light-scan-done result=ok hits=%zu candidates=%zu references=%zu roots=%u ms=%llu", hits.size(),
        candidates.size(), references.size(), rootsFound, (unsigned long long)(GetTickCount64() - started));
}

// The lamp objects the light scan found (2026-12-02: vtable FEAR.exe+0x14EA48 at the object's start, position at +0x20,
// radius at +0x12C, stride 0x138, a server and a client copy of each), every one in the heap, with their first 0x140
// bytes: to tell type, on or off, colour, direction and cone apart against the registry's lamps the scan logs before
inline void Census(LogFunction log)
{
    const auto started = GetTickCount64();
    const auto exe = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    const auto vtable = std::uint32_t(exe + 0x14EA48);
    const auto regions = Regions();
    constexpr std::size_t MaxObjects = 512, Bytes = 0x140;
    Vector<std::uintptr_t> objects;
    Walk(regions, [&](std::uintptr_t at, const std::uint32_t* words, std::size_t count, std::size_t, unsigned r) {
        if (regions[r].type == MEM_IMAGE) return;
        for (std::size_t i = 0; i < count && objects.size() < MaxObjects; ++i)
            if (words[i] == vtable) objects.push_back(at + i * 4);
    });
    log("status stage=light-census objects=%zu vtable=0x%08X ms=%llu", objects.size(), vtable,
        (unsigned long long)(GetTickCount64() - started));
    for (unsigned n = 0; n < objects.size(); ++n) {
        std::uint32_t words[Bytes / 4];
        if (!Read(objects[n], words, sizeof(words))) continue;
        const float* position = reinterpret_cast<const float*>(words + 0x20 / 4);
        log("status stage=light-census-object index=%u address=0x%08X position=%.3f,%.3f,%.3f radius=%.3f", n,
            unsigned(objects[n]), position[0], position[1], position[2], AsFloat(words[0x12C / 4]));
        for (unsigned row = 0; row < Bytes / 64; ++row) {
            char text[16 * 9 + 1];
            for (unsigned i = 0; i < 16; ++i) std::snprintf(text + i * 9, 10, " %08X", words[row * 16 + i]);
            log("status stage=light-census-bytes index=%u offset=0x%03X%s", n, row * 64, text);
        }
    }
}

struct Job {
    std::vector<Lamp> lamps;
    std::vector<Range> exclude;
    LogFunction log;
};

inline DWORD WINAPI Thread(LPVOID parameter)
{
    auto* job = static_cast<Job*>(parameter);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    MEMORY_BASIC_INFORMATION stack{};
    if (VirtualQuery(&stack, &stack, sizeof(stack)) == sizeof(stack))
        scanStack = reinterpret_cast<std::uintptr_t>(stack.AllocationBase);
    bool failed = false;
    std::lock_guard lock(arenaMutex);
    arena.used = 0;
    try {
        // The job's own copies are in the search too
        job->exclude.push_back({reinterpret_cast<std::uintptr_t>(job->lamps.data()),
            reinterpret_cast<std::uintptr_t>(job->lamps.data() + job->lamps.size())});
        job->exclude.push_back({reinterpret_cast<std::uintptr_t>(job), reinterpret_cast<std::uintptr_t>(job + 1)});
        Census(job->log);
        Run(job->lamps, job->exclude, job->log);
    } catch (...) {
        failed = true;
        job->log("error stage=light-scan-failed");
    }
    // The lamps' positions must not stay in freed memory for the next search to find
    std::fill(job->lamps.begin(), job->lamps.end(), Lamp{});
    delete job;
    state.store(failed ? 3 : 2, std::memory_order_relaxed);
    return 0;
}

// The engine's lamps, read from its own objects (Census has the layout): found in the heap when a level starts (and
// again when many of them are gone), their fields read every second, on a thread of their own. Lamps the game draws are
// updated from its draws every frame; these are for the ones it does not draw (out of view), so a second is soon enough
struct EngineLamp {
    float position[3];
    float radius;
    float color[3];       // as the light shaders take it
    std::uint32_t type;   // rt_link::LightType: 0 point, 1 spot, 2 cube
    float rotation[4];    // x, y, z, w: (0, 0, 1) turned by it is a spot's or cube's axis
    float cone[2];        // a spot's full angles across and up, radians
    bool fill;            // type 2: a fill lamp, lit by Sikkmod's PointFill pass on each object (no shadow)
};

namespace engine {
inline std::mutex mutex;
inline std::vector<EngineLamp> lamps;          // under mutex
inline std::atomic<unsigned> generation = 0;   // one up on every read
inline std::atomic<bool> censusWanted = true;
inline std::atomic<bool> running = false;
inline std::atomic<unsigned> objects = 0, censuses = 0;

// Type at +0x105 (1 point, 2 point fill, 4 spot, 5 cube; 3, directional, left out), position +0x20, radius +0x12C,
// intensity +0xE4, colour bytes R, G, B at +0x38, rotation +0xA8, cone +0xF0/+0xF4. The shaders' colour is the
// intensity times the brightest byte over 255 times each byte's share of it to the power 2.2 (within 1 % in game)
inline bool Decode(const std::uint32_t* words, std::uint32_t vtable, EngineLamp& lamp)
{
    if (words[0] != vtable) return false;
    const unsigned kind = (words[0x104 / 4] >> 8) & 0xff;
    // Fill lamps (2) have no light pass of their own: Sikkmod lights each object by up to three of them in its PointFill
    // pass (vObjectFillLightColor, no shadow). Left out, the light rebuilt for hits off screen lacked them and ran far
    // darker than the screen, so a reflection dimmed as its cached screen light aged
    if (kind != 1 && kind != 2 && kind != 4 && kind != 5) return false;
    lamp.type = kind == 1 || kind == 2 ? 0u : kind == 4 ? 1u : 2u;
    lamp.fill = kind == 2;
    for (unsigned i = 0; i < 3; ++i) lamp.position[i] = AsFloat(words[0x20 / 4 + i]);
    lamp.radius = AsFloat(words[0x12C / 4]);
    const float intensity = AsFloat(words[0xE4 / 4]);
    float length = 0;
    for (unsigned i = 0; i < 4; ++i) {
        lamp.rotation[i] = AsFloat(words[0xA8 / 4 + i]);
        length += lamp.rotation[i] * lamp.rotation[i];
    }
    lamp.cone[0] = AsFloat(words[0xF0 / 4]);
    lamp.cone[1] = AsFloat(words[0xF4 / 4]);
    for (float value : {lamp.position[0], lamp.position[1], lamp.position[2], lamp.radius, intensity, length, lamp.cone[0], lamp.cone[1]})
        if (!std::isfinite(value)) return false;
    if (lamp.radius < 1 || lamp.radius > 20000 || !(intensity > 0) || intensity > 16 || length < 0.25f) return false;
    length = std::sqrt(length);
    for (auto& value : lamp.rotation) value /= length;
    const std::uint32_t packed = words[0x38 / 4];
    const float bytes[3] = {float(packed & 0xff), float(packed >> 8 & 0xff), float(packed >> 16 & 0xff)};
    const float brightest = std::max({bytes[0], bytes[1], bytes[2]});
    if (brightest <= 0) return false;
    for (unsigned i = 0; i < 3; ++i) lamp.color[i] = intensity * brightest / 255.0f * std::pow(bytes[i] / brightest, 2.2f);
    return true;
}

inline DWORD WINAPI Thread(LPVOID)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    MEMORY_BASIC_INFORMATION stack{};
    if (VirtualQuery(&stack, &stack, sizeof(stack)) == sizeof(stack))
        engineStack = reinterpret_cast<std::uintptr_t>(stack.AllocationBase);
    const auto vtable = std::uint32_t(reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr)) + 0x14EA48);
    std::vector<std::uintptr_t> addresses;
    unsigned idle = 0;
    for (;;) {
        // Without objects (a menu, a loading screen) another census every ten seconds
        if (censusWanted.exchange(false, std::memory_order_relaxed) || (addresses.empty() && ++idle >= 10)) {
            idle = 0;
            addresses.clear();
            try {
                std::lock_guard lock(arenaMutex);
                arena.used = 0;
                const auto regions = Regions();
                Walk(regions, [&](std::uintptr_t at, const std::uint32_t* words, std::size_t count, std::size_t, unsigned r) {
                    if (regions[r].type == MEM_IMAGE) return;
                    for (std::size_t i = 0; i < count && addresses.size() < 4096; ++i)
                        if (words[i] == vtable) addresses.push_back(at + i * 4);
                });
            } catch (...) {
                addresses.clear();
            }
            censuses.fetch_add(1, std::memory_order_relaxed);
        }
        std::vector<EngineLamp> found;
        std::size_t gone = 0;
        for (const auto address : addresses) {
            std::uint32_t words[0x140 / 4];
            EngineLamp lamp{};
            if (!Read(address, words, sizeof(words)) || words[0] != vtable) {
                ++gone;
                continue;
            }
            if (!Decode(words, vtable, lamp)) continue;
            // Each lamp has two objects (a server's and a client's): one lamp
            const bool known = std::any_of(found.begin(), found.end(), [&](const EngineLamp& other) {
                return other.type == lamp.type && other.fill == lamp.fill && std::abs(other.radius - lamp.radius) < 1 &&
                    std::abs(other.position[0] - lamp.position[0]) < 2 && std::abs(other.position[1] - lamp.position[1]) < 2 &&
                    std::abs(other.position[2] - lamp.position[2]) < 2;
            });
            if (!known) found.push_back(lamp);
        }
        if (gone * 4 > addresses.size()) censusWanted.store(true, std::memory_order_relaxed);
        objects.store(unsigned(addresses.size()), std::memory_order_relaxed);
        {
            std::lock_guard lock(mutex);
            lamps.swap(found);
        }
        generation.fetch_add(1, std::memory_order_release);
        Sleep(1000);
    }
}

inline void Start()
{
    bool expected = false;
    if (!running.compare_exchange_strong(expected, true)) return;
    const HANDLE thread = CreateThread(nullptr, 0, Thread, nullptr, 0, nullptr);
    if (thread) CloseHandle(thread);
    else running.store(false);
}
} // namespace engine

// False while one runs or without lamps
inline bool Start(std::vector<Lamp> lamps, std::vector<Range> exclude, LogFunction log)
{
    if (lamps.empty()) return false;
    int idle = state.load(std::memory_order_relaxed);
    if (idle == 1 || !state.compare_exchange_strong(idle, 1, std::memory_order_relaxed)) return false;
    auto* job = new Job{std::move(lamps), std::move(exclude), log};
    const HANDLE thread = CreateThread(nullptr, 0, Thread, job, 0, nullptr);
    if (!thread) {
        delete job;
        state.store(3, std::memory_order_relaxed);
        return false;
    }
    CloseHandle(thread);
    return true;
}

} // namespace light_scan
