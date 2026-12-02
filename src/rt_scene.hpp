#pragma once

// The scene for ray tracing, gathered on the game's side. F.E.A.R. fills each level's vertex and index buffers once,
// in the managed pool (system memory behind them), so a copy taken when the game unlocks a buffer holds the level's
// geometry for good. Sikkmod's depth pass then draws every opaque object with its own mObjectToClip: each such draw
// is an instance of a range of those buffers, placed in the world by that matrix and the frame's camera.
// D3D-free: the hooks in diagnostics.cpp feed it, tests can drive it directly.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "fsr_camera.hpp"

namespace rt_scene {

// A CPU copy of one managed buffer, filled from the game's own writes
struct BufferCopy {
    std::vector<std::uint8_t> bytes;
    std::uint64_t written = 0;  // bytes the game wrote into it so far (whole-buffer writes count its size)
    std::uint32_t indexSize = 0; // 2 or 4 for an index buffer, 0 for a vertex buffer
};

class Store {
public:
    // The game wrote [offset, offset + size) of a buffer of totalSize bytes; data is what it wrote
    void Write(const void* buffer, std::uint32_t totalSize, std::uint32_t indexSize, std::uint32_t offset,
        std::uint32_t size, const void* data)
    {
        if (!buffer || !data || !totalSize || offset >= totalSize) return;
        if (!size || size > totalSize - offset) size = totalSize - offset;
        std::lock_guard lock(mutex_);
        auto& copy = copies_[buffer];
        if (copy.bytes.size() != totalSize) {
            bytes_ -= copy.bytes.size();
            copy.bytes.assign(totalSize, 0);
            copy.written = 0;
            bytes_ += totalSize;
        }
        copy.indexSize = indexSize;
        std::memcpy(copy.bytes.data() + offset, data, size);
        copy.written += size;
        ++generation_;
    }

    void Erase(const void* buffer)
    {
        std::lock_guard lock(mutex_);
        const auto found = copies_.find(buffer);
        if (found == copies_.end()) return;
        bytes_ -= found->second.bytes.size();
        copies_.erase(found);
        ++generation_;
        ++erasures_;
    }

    // Runs f(const BufferCopy*) under the lock; nullptr for a buffer without a copy
    template <typename F>
    auto With(const void* buffer, F&& f) const
    {
        std::lock_guard lock(mutex_);
        const auto found = copies_.find(buffer);
        return f(found == copies_.end() ? nullptr : &found->second);
    }

    // f(first, second) with the copies of two buffers under one lock
    template <typename F>
    auto WithBoth(const void* first, const void* second, F&& f) const
    {
        std::lock_guard lock(mutex_);
        const auto a = copies_.find(first);
        const auto b = copies_.find(second);
        return f(a == copies_.end() ? nullptr : &a->second, b == copies_.end() ? nullptr : &b->second);
    }

    // The n largest copies, largest first: buffer and size
    std::vector<std::pair<const void*, std::size_t>> Largest(std::size_t n) const
    {
        std::lock_guard lock(mutex_);
        std::vector<std::pair<const void*, std::size_t>> all;
        all.reserve(copies_.size());
        for (const auto& [buffer, copy] : copies_) all.emplace_back(buffer, copy.bytes.size());
        const auto count = std::min(n, all.size());
        std::partial_sort(all.begin(), all.begin() + count, all.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        all.resize(count);
        return all;
    }

    std::size_t Bytes() const { std::lock_guard lock(mutex_); return bytes_; }
    std::size_t Count() const { std::lock_guard lock(mutex_); return copies_.size(); }
    std::uint64_t Generation() const { std::lock_guard lock(mutex_); return generation_; }
    // Copies dropped with their buffers so far: geometry built from them may no longer exist
    std::uint64_t Erasures() const { std::lock_guard lock(mutex_); return erasures_; }

private:
    mutable std::mutex mutex_;
    std::unordered_map<const void*, BufferCopy> copies_;
    std::size_t bytes_ = 0;
    std::uint64_t generation_ = 0;
    std::uint64_t erasures_ = 0;
};

// Where a vertex's position is: D3DDECLTYPE_FLOAT3 or FLOAT4 at this byte offset in stream 0
struct PositionLayout {
    std::uint32_t offset = 0;
    bool valid = false;
};

// A skinned vertex's bones: three weights (D3DDECLTYPE_FLOAT3 or FLOAT4) and four bone indices in bytes
// (D3DCOLOR, which Sikkmod reads back with D3DCOLORtoUBYTE4 into memory order, or UBYTE4), both in stream 0
struct SkinLayout {
    std::uint32_t weightOffset = 0;
    std::uint32_t indexOffset = 0;
    std::uint32_t weightCount = 3;  // FLOAT1 to FLOAT4 in the vertex; the shader reads float4, the missing ones as 0
    // Four bytes instead, as the shader sees them: D3DCOLOR gives x = R, y = G, z = B, bytes 2, 1, 0 in memory
    // (FEAR's characters); UBYTE4N bytes 0, 1, 2. Both over 255
    enum class Packed : std::uint8_t { None, Color, Ubyte4n } packed = Packed::None;
    bool valid = false;
};

// One opaque object drawn in the depth pass this frame
struct Instance {
    const void* vertexBuffer = nullptr;
    const void* indexBuffer = nullptr;
    std::uint32_t streamOffset = 0;   // bytes, from SetStreamSource
    std::uint32_t stride = 0;
    std::int32_t baseVertex = 0;
    std::uint32_t minIndex = 0;
    std::uint32_t vertexCount = 0;
    std::uint32_t startIndex = 0;
    std::uint32_t triangleCount = 0;
    PositionLayout position;
    bool skinned = false;
    SkinLayout skin;
    std::int32_t bones = -1;          // first of its bone registers in its frame's bone store, -1 without
    std::uint32_t boneRegisters = 0;  // 3 a bone
    bool hasWorld = false;           // objectToWorld read from the shader, else derived from the camera at frame end
    float objectToClip[4][4]{};
    float objectToWorld[3][4]{};
    // Alpha tested (fences, grilles, leaves): the diffuse map whose alpha cuts the holes, its texture coordinates
    // (D3DDECLTYPE_FLOAT2 at this offset in stream 0) and the alpha it must pass (D3DRS_ALPHAREF, greater). The map is
    // named by the id the plugin keeps in its private data, not by its address, which a later texture may reuse
    std::uint32_t alphaTexture = 0;
    std::uint32_t uvOffset = 0;
    bool hasUv = false;
    std::uint32_t alphaRef = 96;
};

// The geometry an instance reads, the unit a BLAS will be built for
inline std::uint64_t GeometryKey(const Instance& instance)
{
    std::uint64_t key = 0xcbf29ce484222325ull;
    for (const std::uint64_t part : {std::uint64_t(reinterpret_cast<std::uintptr_t>(instance.vertexBuffer)),
             std::uint64_t(reinterpret_cast<std::uintptr_t>(instance.indexBuffer)), std::uint64_t(instance.streamOffset),
             std::uint64_t(instance.stride), std::uint64_t(std::uint32_t(instance.baseVertex)), std::uint64_t(instance.minIndex),
             std::uint64_t(instance.vertexCount), std::uint64_t(instance.startIndex), std::uint64_t(instance.triangleCount),
             std::uint64_t(instance.position.offset), std::uint64_t(instance.alphaTexture),
             std::uint64_t(instance.uvOffset), std::uint64_t(instance.alphaRef)})
        key = (key ^ part) * 0x100000001b3ull;
    return key;
}

// A depth draw and an ambient draw can partition the same vertex/index streams differently.
inline std::uint64_t MaterialRangeKey(const Instance& instance)
{
    std::uint64_t key = 0xcbf29ce484222325ull;
    for (const std::uint64_t part : {std::uint64_t(reinterpret_cast<std::uintptr_t>(instance.vertexBuffer)),
             std::uint64_t(reinterpret_cast<std::uintptr_t>(instance.indexBuffer)), std::uint64_t(instance.streamOffset),
             std::uint64_t(instance.stride), std::uint64_t(std::uint32_t(instance.baseVertex))})
        key = (key ^ part) * 0x100000001b3ull;
    return key;
}

enum class Problem : unsigned { None, NoVertexCopy, NoIndexCopy, VertexRange, IndexRange, IndexValue, Position, Count };

inline const char* ProblemName(Problem problem)
{
    static const char* names[] = {"none", "no-vertex-copy", "no-index-copy", "vertex-range", "index-range", "index-value",
        "position-layout"};
    return names[unsigned(problem)];
}

// Whether an instance's triangles can be built from the copies: every index in range of the vertex copy, the
// positions readable. Reads each index once.
inline Problem Check(const Store& store, const Instance& instance)
{
    if (!instance.position.valid || instance.stride < instance.position.offset + 12) return Problem::Position;
    return store.WithBoth(instance.indexBuffer, instance.vertexBuffer, [&](const BufferCopy* indices, const BufferCopy* vertices) {
        if (!indices || !indices->indexSize) return Problem::NoIndexCopy;
        if (!vertices || vertices->indexSize) return Problem::NoVertexCopy;
        const std::uint64_t first = std::uint64_t(instance.startIndex) * indices->indexSize;
        const std::uint64_t count = std::uint64_t(instance.triangleCount) * 3;
        if (first + count * indices->indexSize > indices->bytes.size()) return Problem::IndexRange;
        std::uint32_t lowest = 0xffffffffu, highest = 0;
        for (std::uint64_t i = 0; i < count; ++i) {
            std::uint32_t index = 0;
            if (indices->indexSize == 2) {
                std::uint16_t value;
                std::memcpy(&value, indices->bytes.data() + first + i * 2, 2);
                index = value;
            } else {
                std::memcpy(&index, indices->bytes.data() + first + i * 4, 4);
            }
            lowest = std::min(lowest, index);
            highest = std::max(highest, index);
        }
        if (!count) return Problem::IndexRange;
        if (lowest < instance.minIndex || highest >= std::uint64_t(instance.minIndex) + instance.vertexCount)
            return Problem::IndexValue;
        const std::int64_t begin = std::int64_t(instance.streamOffset) + (std::int64_t(instance.baseVertex) + lowest) * instance.stride;
        const std::int64_t end = std::int64_t(instance.streamOffset) + (std::int64_t(instance.baseVertex) + highest) * instance.stride +
            instance.position.offset + 12;
        if (begin < 0 || end > std::int64_t(vertices->bytes.size())) return Problem::VertexRange;
        return Problem::None;
    });
}

// objectToWorld from the object's and the camera's clip transforms: inverse(world to clip) * object to clip
inline bool DeriveWorld(const fsr_live::Matrix& clipToWorld, Instance& instance)
{
    fsr_live::Matrix objectToClip{};
    for (unsigned r = 0; r < 4; ++r)
        for (unsigned c = 0; c < 4; ++c) objectToClip[r][c] = instance.objectToClip[r][c];
    const auto world = fsr_live::Multiply(clipToWorld, objectToClip);
    // An affine result: the bottom row 0 0 0 1 within rounding
    const double w = world[3][3];
    if (!std::isfinite(w) || std::abs(w) < 1e-9) return false;
    for (unsigned c = 0; c < 3; ++c)
        if (std::abs(world[3][c] / w) > 1e-3) return false;
    for (unsigned r = 0; r < 3; ++r)
        for (unsigned c = 0; c < 4; ++c) {
            const double value = world[r][c] / w;
            if (!std::isfinite(value)) return false;
            instance.objectToWorld[r][c] = float(value);
        }
    instance.hasWorld = true;
    return true;
}

// The instance's triangles as their own small mesh: the float3 positions of the vertices they use, in the order first
// used, and the triangles' indices into them. False when the copies don't hold it (see Check).
inline bool Extract(const Store& store, const Instance& instance, std::vector<float>& positions, std::vector<std::uint32_t>& indices)
{
    positions.clear();
    indices.clear();
    if (Check(store, instance) != Problem::None) return false;
    return store.WithBoth(instance.indexBuffer, instance.vertexBuffer, [&](const BufferCopy* indexCopy, const BufferCopy* vertexCopy) {
        if (!indexCopy || !vertexCopy) return false;
        std::vector<std::uint32_t> remap(instance.vertexCount, 0xffffffffu);
        const std::uint64_t first = std::uint64_t(instance.startIndex) * indexCopy->indexSize;
        const std::uint64_t count = std::uint64_t(instance.triangleCount) * 3;
        indices.reserve(count);
        for (std::uint64_t i = 0; i < count; ++i) {
            std::uint32_t index = 0;
            if (indexCopy->indexSize == 2) {
                std::uint16_t value;
                std::memcpy(&value, indexCopy->bytes.data() + first + i * 2, 2);
                index = value;
            } else {
                std::memcpy(&index, indexCopy->bytes.data() + first + i * 4, 4);
            }
            auto& local = remap[index - instance.minIndex];
            if (local == 0xffffffffu) {
                local = std::uint32_t(positions.size() / 3);
                const std::size_t at = std::size_t(instance.streamOffset) +
                    std::size_t(std::int64_t(instance.baseVertex) + index) * instance.stride + instance.position.offset;
                float position[3];
                std::memcpy(position, vertexCopy->bytes.data() + at, sizeof(position));
                positions.insert(positions.end(), position, position + 3);
            }
            indices.push_back(local);
        }
        return true;
    });
}

// A skinned piece's unposed triangles as Extract gives them, with each vertex's three weights and bones read once: a
// pose is then only the bones applied (PoseSkinned). Built every pose from the buffers, the walks over the indices and
// a remap the size of the whole character buffer cost tens of milliseconds a frame with a few bodies in view
struct SkinnedMesh {
    std::vector<float> bind;          // three a vertex, in Extract's order
    std::vector<float> weights;       // three a vertex
    std::vector<std::uint8_t> bones;  // three a vertex
    std::vector<std::uint32_t> indices;
    bool valid = false;
};

inline bool BuildSkinnedMesh(const Store& store, const Instance& instance, SkinnedMesh& mesh)
{
    mesh = {};
    if (!instance.skin.valid) return false;
    if (!Extract(store, instance, mesh.bind, mesh.indices)) return false;
    const std::size_t vertices = mesh.bind.size() / 3;
    mesh.weights.assign(vertices * 3, 0.0f);
    mesh.bones.assign(vertices * 3, 0);
    // Extract keeps the vertices in the order the triangles first use them: walk the indices again to find each one's source
    mesh.valid = store.WithBoth(instance.indexBuffer, instance.vertexBuffer, [&](const BufferCopy* indexCopy, const BufferCopy* vertexCopy) {
        if (!indexCopy || !vertexCopy) return false;
        const std::uint64_t first = std::uint64_t(instance.startIndex) * indexCopy->indexSize;
        const std::uint64_t count = std::uint64_t(instance.triangleCount) * 3;
        const std::size_t need = std::size_t(instance.stride);
        const auto packed = instance.skin.packed;
        const std::uint32_t weightCount = packed != SkinLayout::Packed::None ? 1u : std::min(instance.skin.weightCount, 3u); // SkinPoint uses x, y, z
        if (instance.skin.weightOffset + weightCount * 4 > need || instance.skin.indexOffset + 4 > need) return false;
        std::vector<bool> done(vertices, false);
        for (std::uint64_t i = 0; i < count; ++i) {
            std::uint32_t index = 0;
            if (indexCopy->indexSize == 2) {
                std::uint16_t value;
                std::memcpy(&value, indexCopy->bytes.data() + first + i * 2, 2);
                index = value;
            } else {
                std::memcpy(&index, indexCopy->bytes.data() + first + i * 4, 4);
            }
            const std::uint32_t local = mesh.indices[i];
            if (done[local]) continue;
            done[local] = true;
            const std::size_t vertex = std::size_t(instance.streamOffset) + std::size_t(std::int64_t(instance.baseVertex) + index) * instance.stride;
            if (vertex + need > vertexCopy->bytes.size()) return false;
            float* weights = &mesh.weights[std::size_t(local) * 3];
            if (packed == SkinLayout::Packed::None) {
                std::memcpy(weights, vertexCopy->bytes.data() + vertex + instance.skin.weightOffset, weightCount * 4);
            } else {
                std::uint8_t bytes[4];
                std::memcpy(bytes, vertexCopy->bytes.data() + vertex + instance.skin.weightOffset, sizeof(bytes));
                const bool color = packed == SkinLayout::Packed::Color;
                for (unsigned b = 0; b < 3; ++b) weights[b] = bytes[color ? 2 - b : b] / 255.0f;
            }
            std::memcpy(&mesh.bones[std::size_t(local) * 3], vertexCopy->bytes.data() + vertex + instance.skin.indexOffset, 3);
            for (unsigned b = 0; b < 3; ++b)
                if (!std::isfinite(weights[b])) return false;
        }
        return true;
    });
    return mesh.valid;
}

// The bones applied as Sikkmod's SkinPoint does: the weighted sum of three bones' 3x4 rows applied to each vertex, in
// object space before mObjectToClip
inline bool PoseSkinned(const SkinnedMesh& mesh, const float (*bones)[4], std::uint32_t boneRegisters, std::vector<float>& positions)
{
    if (!mesh.valid || !bones || boneRegisters < 3) return false;
    const std::uint32_t boneCount = boneRegisters / 3;
    const std::size_t vertices = mesh.bind.size() / 3;
    positions.resize(mesh.bind.size());
    for (std::size_t v = 0; v < vertices; ++v) {
        const float* p = &mesh.bind[v * 3];
        float result[3] = {0, 0, 0};
        for (unsigned b = 0; b < 3; ++b) {
            const float weight = mesh.weights[v * 3 + b];
            if (weight == 0) continue; // an unused influence may name any bone
            const std::uint8_t which = mesh.bones[v * 3 + b];
            if (which >= boneCount) return false;
            const float (*bone)[4] = bones + which * 3;
            for (unsigned r = 0; r < 3; ++r)
                result[r] += weight * (bone[r][0] * p[0] + bone[r][1] * p[1] + bone[r][2] * p[2] + bone[r][3]);
        }
        positions[v * 3] = result[0];
        positions[v * 3 + 1] = result[1];
        positions[v * 3 + 2] = result[2];
    }
    return true;
}

// The texture coordinates of an instance's triangles, three float2 a triangle in the order Extract gives its triangles
inline bool ExtractUvs(const Store& store, const Instance& instance, std::vector<float>& uvs)
{
    uvs.clear();
    if ((!instance.hasUv && !instance.alphaTexture) || instance.uvOffset + 8 > instance.stride) return false;
    return store.WithBoth(instance.indexBuffer, instance.vertexBuffer, [&](const BufferCopy* indexCopy, const BufferCopy* vertexCopy) {
        if (!indexCopy || !vertexCopy || (indexCopy->indexSize != 2 && indexCopy->indexSize != 4)) return false;
        const std::uint64_t first = std::uint64_t(instance.startIndex) * indexCopy->indexSize;
        const std::uint64_t count = std::uint64_t(instance.triangleCount) * 3;
        if (first + count * indexCopy->indexSize > indexCopy->bytes.size()) return false;
        uvs.reserve(count * 2);
        for (std::uint64_t i = 0; i < count; ++i) {
            std::uint32_t index = 0;
            if (indexCopy->indexSize == 2) {
                std::uint16_t value;
                std::memcpy(&value, indexCopy->bytes.data() + first + i * 2, 2);
                index = value;
            } else {
                std::memcpy(&index, indexCopy->bytes.data() + first + i * 4, 4);
            }
            const std::int64_t at = std::int64_t(instance.streamOffset) + (std::int64_t(instance.baseVertex) + index) * instance.stride +
                instance.uvOffset;
            if (at < 0 || std::size_t(at) + 8 > vertexCopy->bytes.size()) return false;
            float uv[2];
            std::memcpy(uv, vertexCopy->bytes.data() + at, sizeof(uv));
            uvs.push_back(std::isfinite(uv[0]) ? uv[0] : 0.0f);
            uvs.push_back(std::isfinite(uv[1]) ? uv[1] : 0.0f);
        }
        return true;
    });
}

// The diffuse map's alpha, kept before the test so the ray can filter it at the hit's texture coordinates
struct AlphaImage {
    std::uint32_t width = 0, height = 0;
    std::vector<std::uint8_t> texels;
};

// Halve an alpha image until both sides fit maxSide, each texel the largest of the 2x2 it covers (an odd last row or
// column folds into the one before), so a solid of one texel still passes the test where a box filter loses it
inline void HalveAlphaByMaximum(AlphaImage& image, std::uint32_t maxSide)
{
    while (image.width > maxSide || image.height > maxSide) {
        const std::uint32_t width = std::max(1u, image.width / 2), height = std::max(1u, image.height / 2);
        std::vector<std::uint8_t> halved(std::size_t(width) * height, 0);
        for (std::uint32_t y = 0; y < image.height; ++y)
            for (std::uint32_t x = 0; x < image.width; ++x) {
                auto& texel = halved[std::size_t(std::min(y / 2, height - 1)) * width + std::min(x / 2, width - 1)];
                texel = std::max(texel, image.texels[std::size_t(y) * image.width + x]);
            }
        image.width = width;
        image.height = height;
        image.texels = std::move(halved);
    }
}

// D3DFORMAT values the alpha images are read from (the D3D-free side of them)
enum class AlphaFormat : std::uint32_t {
    A8R8G8B8 = 21, A1R5G5B5 = 25, A4R4G4B4 = 26, A8 = 28,
    Dxt1 = 0x31545844, Dxt3 = 0x33545844, Dxt5 = 0x35545844,
};

// The alpha channel of one locked level; false for a format it does not read
inline bool ReadAlphaImage(std::uint32_t format, const std::uint8_t* data, std::size_t pitch, std::uint32_t width,
    std::uint32_t height, AlphaImage& image)
{
    image.width = width;
    image.height = height;
    image.texels.resize(std::size_t(width) * height);
    switch (AlphaFormat(format)) {
    case AlphaFormat::A8R8G8B8:
        for (std::uint32_t y = 0; y < height; ++y)
            for (std::uint32_t x = 0; x < width; ++x)
                image.texels[y * width + x] = data[y * pitch + x * 4 + 3];
        return true;
    case AlphaFormat::A8:
        for (std::uint32_t y = 0; y < height; ++y)
            std::memcpy(image.texels.data() + y * width, data + y * pitch, width);
        return true;
    case AlphaFormat::A1R5G5B5:
    case AlphaFormat::A4R4G4B4:
        for (std::uint32_t y = 0; y < height; ++y)
            for (std::uint32_t x = 0; x < width; ++x) {
                std::uint16_t texel;
                std::memcpy(&texel, data + y * pitch + x * 2, 2);
                image.texels[y * width + x] = std::uint8_t(AlphaFormat(format) == AlphaFormat::A1R5G5B5
                    ? (texel >> 15) * 255 : (texel >> 12) * 17);
            }
        return true;
    case AlphaFormat::Dxt1:
    case AlphaFormat::Dxt3:
    case AlphaFormat::Dxt5: {
        const bool dxt1 = AlphaFormat(format) == AlphaFormat::Dxt1, dxt3 = AlphaFormat(format) == AlphaFormat::Dxt3;
        const std::size_t blockBytes = dxt1 ? 8 : 16;
        for (std::uint32_t by = 0; by < (height + 3) / 4; ++by)
            for (std::uint32_t bx = 0; bx < (width + 3) / 4; ++bx) {
                const std::uint8_t* block = data + by * pitch + bx * blockBytes;
                std::uint32_t alpha[16];
                if (dxt1) {
                    // Three-colour blocks (first colour not above the second) leave index 3 transparent
                    std::uint16_t c0, c1;
                    std::uint32_t indices;
                    std::memcpy(&c0, block, 2);
                    std::memcpy(&c1, block + 2, 2);
                    std::memcpy(&indices, block + 4, 4);
                    for (unsigned i = 0; i < 16; ++i)
                        alpha[i] = c0 <= c1 && ((indices >> (2 * i)) & 3) == 3 ? 0 : 255;
                } else if (dxt3) {
                    for (unsigned i = 0; i < 16; ++i) alpha[i] = ((block[i / 2] >> (4 * (i & 1))) & 15) * 17;
                } else {
                    const std::uint32_t a0 = block[0], a1 = block[1];
                    std::uint64_t indices = 0;
                    for (unsigned i = 0; i < 6; ++i) indices |= std::uint64_t(block[2 + i]) << (8 * i);
                    for (unsigned i = 0; i < 16; ++i) {
                        const std::uint32_t code = std::uint32_t(indices >> (3 * i)) & 7;
                        std::uint32_t value;
                        if (code == 0) value = a0;
                        else if (code == 1) value = a1;
                        else if (a0 > a1) value = ((8 - code) * a0 + (code - 1) * a1) / 7;
                        else if (code < 6) value = ((6 - code) * a0 + (code - 1) * a1) / 5;
                        else value = code == 6 ? 0 : 255;
                        alpha[i] = value;
                    }
                }
                for (unsigned i = 0; i < 16; ++i) {
                    const std::uint32_t x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
                    if (x < width && y < height) image.texels[y * width + x] = std::uint8_t(alpha[i]);
                }
            }
        return true;
    }
    }
    image = {};
    return false;
}

// The level itself: placed by the identity, drawn in world coordinates
inline bool PlacedAsIs(const Instance& instance)
{
    if (!instance.hasWorld) return false;
    for (unsigned r = 0; r < 3; ++r)
        for (unsigned c = 0; c < 4; ++c) {
            const float expected = r == c ? 1.0f : 0.0f;
            if (std::abs(instance.objectToWorld[r][c] - expected) > (c == 3 ? 0.5f : 1e-3f)) return false;
        }
    return true;
}

// What one frame of instances adds up to, for the log
struct FrameStats {
    unsigned instances = 0, skinned = 0, worldFromShader = 0, worldFromCamera = 0, worldMissing = 0;
    unsigned geometries = 0, usableGeometries = 0;
    std::uint64_t triangles = 0, usableTriangles = 0, uniqueTriangles = 0;
    std::array<unsigned, unsigned(Problem::Count)> problems{};
};

class Frame {
public:
    static constexpr std::size_t MaxInstances = 16384;

    // bones: the instance's bone registers (instance.boneRegisters of them), kept with the frame
    void Add(Instance instance, const float (*bones)[4] = nullptr)
    {
        if (instances_.size() >= MaxInstances) {
            ++dropped_;
            return;
        }
        if (bones && instance.boneRegisters) {
            instance.bones = std::int32_t(bones_.size());
            for (std::uint32_t i = 0; i < instance.boneRegisters; ++i)
                bones_.push_back({bones[i][0], bones[i][1], bones[i][2], bones[i][3]});
        } else {
            instance.bones = -1;
        }
        instances_.push_back(instance);
    }

    // The bone registers of an instance of the last finished frame, or nullptr
    const float (*LastBones(const Instance& instance) const)[4]
    {
        if (instance.bones < 0 || std::size_t(instance.bones) + instance.boneRegisters > lastBones_.size()) return nullptr;
        static_assert(sizeof(std::array<float, 4>) == 16);
        return reinterpret_cast<const float (*)[4]>(lastBones_[std::size_t(instance.bones)].data());
    }

    // Places the instances read without objectToWorld, checks the geometry and counts; clears the frame
    FrameStats Finish(const Store& store, const fsr_live::Matrix* clipToWorld)
    {
        FrameStats stats;
        std::unordered_map<std::uint64_t, Problem> checked;
        for (auto& instance : instances_) {
            ++stats.instances;
            stats.skinned += instance.skinned;
            if (instance.hasWorld) ++stats.worldFromShader;
            else if (clipToWorld && DeriveWorld(*clipToWorld, instance)) ++stats.worldFromCamera;
            else ++stats.worldMissing;
            stats.triangles += instance.triangleCount;
            const auto key = GeometryKey(instance);
            auto [entry, inserted] = checked.try_emplace(key, Problem::None);
            if (inserted) {
                entry->second = Check(store, instance);
                ++stats.geometries;
                ++stats.problems[unsigned(entry->second)];
                if (entry->second == Problem::None) {
                    ++stats.usableGeometries;
                    stats.uniqueTriangles += instance.triangleCount;
                }
            }
            if (entry->second == Problem::None) stats.usableTriangles += instance.triangleCount;
        }
        last_.swap(instances_);
        instances_.clear();
        lastBones_.swap(bones_);
        bones_.clear();
        return stats;
    }

    const std::vector<Instance>& Last() const { return last_; }
    unsigned Dropped() const { return dropped_; }

private:
    std::vector<Instance> instances_, last_;
    std::vector<std::array<float, 4>> bones_, lastBones_;
    unsigned dropped_ = 0;
};

} // namespace rt_scene
