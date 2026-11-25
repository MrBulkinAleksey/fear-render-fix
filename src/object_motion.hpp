#pragma once

// Motion of moving objects for FSR. Sikkmod's depth pass draws every opaque object with its own mObjectToClip and
// writes clip z into TEXCOORD0. A copy of its pixel shader also writes, to a second render target, how far the pixel's
// surface moved since the previous frame: with this object's previous mObjectToClip, found by the draw's geometry,
// previous clip = previous * inverse(current) * current clip. The helper uses that motion where it was written and
// the camera's elsewhere (sky, transparent effects, objects seen for the first time).

#include <d3d9.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <span>
#include <unordered_map>
#include <vector>

#include "fsr_camera.hpp"
#include "object_motion_bytecode.hpp"
#include "shader_bytecode.hpp"

namespace object_motion {

constexpr UINT FirstConstant = 200;
constexpr UINT ConstantCount = 5;
using Constants = std::array<std::array<float, 4>, ConstantCount>;

constexpr DWORD RegisterType(DWORD token)
{
    return ((token >> 28) & 7) | ((token >> 8) & 0x18);
}

// Sikkmod's depth-pass vertex shaders and the register their preshader leaves 1 / (4 * far plane) in: the factor
// from clip z to TEXCOORD0.x
inline int DepthScaleRegister(std::uint64_t vertexShader)
{
    switch (vertexShader) {
    case 0xd727774dec97ffb7: case 0xbdfa437f728c65e8: case 0x6378495bdfa51fa5: case 0xb7dfbe12103502f9:
        return 4;   // rigid
    case 0x3a34b33dd2f850b5: case 0x74ac74f5acc1052f: case 0x703ec30662939380:
        return 76;  // skeletal, after the bones
    default:
        return -1;
    }
}

// The depth-pass pixel shader that also writes the motion to oC1, or no tokens
inline std::vector<DWORD> Link(std::span<const DWORD> source)
{
    constexpr DWORD Version = 0xffff0300, End = 0xffff;
    if (source.empty() || source.front() != Version) return {};
    std::vector<DWORD> literals, declarations, body;
    int texcoord = -1;
    bool hasPosition = false;
    std::size_t offset = 1;
    for (; offset < source.size();) {
        const DWORD token = source[offset];
        if (token == End) break;
        const auto length = shader_bytecode::TokenLength(source, offset);
        if (!length) return {};
        const DWORD opcode = token & 0xffff;
        if (opcode == 0xfffe) {
            offset += length;
            continue;
        }
        if (opcode == D3DSIO_CALL || opcode == D3DSIO_CALLNZ || opcode == D3DSIO_LABEL || opcode == D3DSIO_RET) return {};
        const bool literal = opcode == D3DSIO_DEF || opcode == D3DSIO_DEFI || opcode == D3DSIO_DEFB;
        const bool declaration = opcode == D3DSIO_DCL;
        for (std::size_t p = declaration ? 2 : 1; p < (literal ? 2 : length); ++p) {
            const DWORD operand = source[offset + p];
            if (!(operand & 0x80000000)) continue;
            const DWORD type = RegisterType(operand), reg = operand & 0x7ff;
            // The appended code owns r28-r31, c200-c223 and oC1
            if ((type == D3DSPR_TEMP && reg >= 28) || (type == D3DSPR_CONST && reg >= 200) ||
                (type == D3DSPR_COLOROUT && reg != 0)) return {};
            if ((type == D3DSPR_CONST || type == D3DSPR_TEMP) && (operand & 0x2000)) return {};
            if (declaration && type == D3DSPR_MISCTYPE && reg == 0) hasPosition = true;
            if (declaration && type == D3DSPR_INPUT && (source[offset + 1] & 0x1f) == D3DDECLUSAGE_TEXCOORD &&
                ((source[offset + 1] >> 16) & 0xf) == 0 && (operand & 0x10000)) texcoord = int(reg);
        }
        auto& section = literal ? literals : declaration ? declarations : body;
        section.insert(section.end(), source.begin() + offset, source.begin() + offset + length);
        offset += length;
    }
    if (offset + 1 != source.size() || texcoord < 0) return {};

    std::vector<DWORD> result{Version};
    result.insert(result.end(), literals.begin(), literals.end());
    result.insert(result.end(), std::begin(Literals), std::end(Literals));
    result.insert(result.end(), declarations.begin(), declarations.end());
    if (!hasPosition) result.insert(result.end(), std::begin(PositionDeclaration), std::end(PositionDeclaration));
    result.insert(result.end(), body.begin(), body.end());
    for (std::size_t i = 0; i < std::size(MotionCode);) {
        const DWORD token = MotionCode[i];
        const auto length = 1 + ((token >> 24) & 0xf);
        result.push_back(token);
        for (std::size_t p = 1; p < length; ++p) {
            DWORD operand = MotionCode[i + p];
            // TEXCOORD0 of the appended code is the depth shader's own input
            if (RegisterType(operand) == D3DSPR_INPUT) operand = (operand & ~0x7ffu) | DWORD(texcoord);
            result.push_back(operand);
        }
        i += length;
    }
    result.push_back(End);
    return result;
}

class Shaders {
public:
    void Reset()
    {
        for (const auto& [hash, shader] : patches_)
            if (shader) IDirect3DPixelShader9_Release(shader);
        patches_.clear();
        device_ = nullptr;
    }

    IDirect3DPixelShader9* Get(IDirect3DDevice9* device, IDirect3DPixelShader9* source, std::uint64_t hash)
    {
        if (device != device_) {
            Reset();
            device_ = device;
        }
        auto [entry, inserted] = patches_.try_emplace(hash, nullptr);
        if (!inserted) return entry->second;
        UINT size = 0;
        if (FAILED(IDirect3DPixelShader9_GetFunction(source, nullptr, &size)) || !size || size > 65536 || size % sizeof(DWORD))
            return nullptr;
        std::vector<DWORD> original(size / sizeof(DWORD));
        if (FAILED(IDirect3DPixelShader9_GetFunction(source, original.data(), &size))) return nullptr;
        const auto patched = Link(original);
        if (patched.empty() || FAILED(IDirect3DDevice9_CreatePixelShader(device, patched.data(), &entry->second)))
            entry->second = nullptr;
        return entry->second;
    }

private:
    std::unordered_map<std::uint64_t, IDirect3DPixelShader9*> patches_;
    IDirect3DDevice9* device_ = nullptr;
};

using Matrix = std::array<std::array<float, 4>, 4>;

// Each drawn object's mObjectToClip by the identity of its draw: the geometry it reads, the draw's range and which
// draw of that geometry it is in the frame (several soldiers can share one mesh)
class History {
public:
    std::uint64_t Key(std::uint64_t geometry)
    {
        const auto count = occurrences_[geometry]++;
        return geometry ^ (std::uint64_t(count) * 0x9e3779b97f4a7c15ull);
    }

    const Matrix* Previous(std::uint64_t key) const
    {
        const auto found = previous_.find(key);
        return found == previous_.end() ? nullptr : &found->second;
    }

    void Store(std::uint64_t key, const Matrix& matrix)
    {
        if (current_.size() < 32768) current_[key] = matrix;
    }

    void EndFrame()
    {
        previous_.swap(current_);
        current_.clear();
        occurrences_.clear();
    }

    void Clear()
    {
        previous_.clear();
        current_.clear();
        occurrences_.clear();
    }

private:
    std::unordered_map<std::uint64_t, Matrix> previous_, current_;
    std::unordered_map<std::uint64_t, unsigned> occurrences_;
};

// The pixel shader's constants for one object, or false for a matrix that is not a D3D perspective projection.
// Without a previous matrix the w row stays zero and the shader writes "no object motion".
inline bool Prepare(const Matrix& current, const Matrix* previous, float depthScale, unsigned width, unsigned height,
    Constants& constants)
{
    // clip z = zFromW * clip w + zIntercept, from the rows of this object's own projection
    unsigned axis = 0;
    for (unsigned i = 1; i < 3; ++i)
        if (std::abs(current[3][i]) > std::abs(current[3][axis])) axis = i;
    if (std::abs(current[3][axis]) < 1e-12f) return false;
    const double zFromW = double(current[2][axis]) / current[3][axis];
    const double zIntercept = current[2][3] - zFromW * current[3][3];
    for (unsigned i = 0; i < 3; ++i) {
        const double expected = zFromW * current[3][i];
        if (std::abs(current[2][i] - expected) > 1e-3 * (std::abs(expected) + std::abs(current[2][i]) + 1e-6)) return false;
    }
    if (!std::isfinite(zFromW) || std::abs(zFromW) < 1e-9 || !std::isfinite(depthScale) || depthScale <= 0) return false;

    constants = {};
    constants[3] = {2.0f / float(width), 2.0f / float(height), depthScale, 0.0f};
    constants[4] = {float(zFromW), float(zIntercept), 0.5f * float(width), 0.5f * float(height)};
    if (!previous) return true;
    fsr_live::Matrix now{}, before{};
    for (unsigned r = 0; r < 4; ++r)
        for (unsigned c = 0; c < 4; ++c) {
            now[r][c] = current[r][c];
            before[r][c] = (*previous)[r][c];
        }
    fsr_live::Matrix reproject{};
    try {
        reproject = fsr_live::Multiply(before, fsr_live::Inverse(now));
    } catch (const std::runtime_error&) {
        return true;
    }
    constexpr unsigned Rows[3] = {0, 1, 3};
    for (unsigned i = 0; i < 3; ++i)
        for (unsigned c = 0; c < 4; ++c) {
            const double value = reproject[Rows[i]][c];
            if (!std::isfinite(value)) {
                constants[0] = constants[1] = constants[2] = {};
                return true;
            }
            constants[i][c] = float(value);
        }
    return true;
}

} // namespace object_motion
