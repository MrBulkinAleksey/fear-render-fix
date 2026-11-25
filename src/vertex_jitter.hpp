#pragma once

// FSR's sub-pixel shift for a vertex shader whose constant table names no mObjectToClip, such as the game's own
// shader model 1 and 2 shaders that draw blood and other decals onto the scene's depth. Every write to the position
// output goes to a free temporary instead; at the end the shader writes
//   oPos.xy = temp.xy + temp.w * c[Constant].xy,   oPos.zw = temp.zw
// which is the shift JitterDraw adds to a perspective mObjectToClip, so the decal stays on the shifted surface.

#include <d3d9.h>

#include <cstdint>
#include <span>
#include <unordered_map>
#include <vector>

#include "shader_bytecode.hpp"

namespace vertex_jitter {

constexpr DWORD End = 0xffff;

constexpr DWORD RegisterType(DWORD token)
{
    return ((token >> 28) & 7) | ((token >> 8) & 0x18);
}

constexpr DWORD Register(DWORD type, DWORD index)
{
    return 0x80000000 | ((type & 7) << 28) | ((type & 0x18) << 8) | index;
}

struct Patched {
    std::vector<DWORD> tokens;
    DWORD constant = 0; // float constant register that holds the shift
};

// The shader with its position output shifted, or no tokens when it cannot be done safely
inline Patched Link(std::span<const DWORD> source)
{
    if (source.size() < 2 || (source[0] >> 16) != 0xfffe) return {};
    const DWORD major = (source[0] >> 8) & 0xff;
    if (major < 1 || major > 3) return {};
    const DWORD temps = major == 3 ? 32 : 12;

    // Position output: oPos below shader model 3, the output a dcl_position declares in 3.0
    int positionOutput = -1;
    unsigned highestTemp = 0;
    bool anyTemp = false;
    std::vector<bool> usedConstant(256);
    std::vector<std::size_t> instructions;
    std::size_t endOffset = 0;
    for (std::size_t offset = 1; offset < source.size();) {
        const DWORD token = source[offset];
        if (token == End) {
            endOffset = offset;
            break;
        }
        const auto length = shader_bytecode::TokenLength(source, offset);
        if (!length) return {};
        const DWORD opcode = token & 0xffff;
        if (opcode == 0xfffe) {
            offset += length;
            continue;
        }
        instructions.push_back(offset);
        const bool literal = opcode == D3DSIO_DEF || opcode == D3DSIO_DEFI || opcode == D3DSIO_DEFB;
        const bool declaration = opcode == D3DSIO_DCL;
        const std::size_t first = declaration ? 2 : 1, last = literal ? 2 : length;
        for (std::size_t p = first; p < last; ++p) {
            const DWORD operand = source[offset + p];
            if (!(operand & 0x80000000)) continue;
            const DWORD type = RegisterType(operand), index = operand & 0x7ff;
            if (type == D3DSPR_TEMP) {
                anyTemp = true;
                if (index > highestTemp) highestTemp = index;
            }
            if (type == D3DSPR_CONST && index < usedConstant.size()) usedConstant[index] = true;
            if (declaration && type == D3DSPR_OUTPUT && (source[offset + 1] & 0x1f) == D3DDECLUSAGE_POSITION &&
                ((source[offset + 1] >> 16) & 0xf) == 0) positionOutput = int(index);
        }
        offset += length;
    }
    if (!endOffset || endOffset + 1 != source.size()) return {};
    const DWORD temp = anyTemp ? highestTemp + 1 : 0;
    if (temp >= temps) return {};
    DWORD constant = 255;
    while (constant > 0 && usedConstant[constant]) --constant;
    if (!constant) return {};

    const DWORD positionType = major == 3 ? D3DSPR_OUTPUT : D3DSPR_RASTOUT;
    const DWORD positionIndex = major == 3 ? DWORD(positionOutput) : 0;
    if (major == 3 && positionOutput < 0) return {};
    const auto isPosition = [&](DWORD operand) {
        return RegisterType(operand) == positionType && (operand & 0x7ff) == positionIndex;
    };

    Patched result;
    result.constant = constant;
    auto& out = result.tokens;
    out.assign(source.begin(), source.begin() + endOffset);
    unsigned writes = 0;
    for (const auto offset : instructions) {
        const DWORD opcode = source[offset] & 0xffff;
        if (opcode == D3DSIO_DCL || opcode == D3DSIO_DEF || opcode == D3DSIO_DEFI || opcode == D3DSIO_DEFB) continue;
        const DWORD destination = source[offset + 1];
        if (!(destination & 0x80000000) || !isPosition(destination)) continue;
        if (destination & 0x2000) return {};
        // Keep the write mask and the result modifiers, send it to the temporary
        out[offset + 1] = (destination & 0x0fff0000) | Register(D3DSPR_TEMP, temp);
        ++writes;
    }
    // Anything reading the position output back would now read something else
    for (const auto offset : instructions) {
        const auto length = shader_bytecode::TokenLength(source, offset);
        const DWORD opcode = source[offset] & 0xffff;
        if (opcode == D3DSIO_DCL || opcode == D3DSIO_DEF || opcode == D3DSIO_DEFI || opcode == D3DSIO_DEFB) continue;
        for (std::size_t p = 2; p < length; ++p)
            if ((source[offset + p] & 0x80000000) && isPosition(source[offset + p])) return {};
    }
    if (!writes) return {};

    // Shader model 1 has no length bits in its instruction tokens
    const auto instruction = [&](DWORD opcode, DWORD parameters) {
        return major >= 2 ? opcode | (parameters << 24) : opcode;
    };
    constexpr DWORD Identity = 0xe4 << 16, W = 0xff << 16;
    const DWORD position = Register(positionType, positionIndex);
    const DWORD shifted[] = {
        instruction(D3DSIO_MAD, 4), position | (0x3 << 16), Register(D3DSPR_TEMP, temp) | W,
        Register(D3DSPR_CONST, constant) | Identity, Register(D3DSPR_TEMP, temp) | Identity,
        instruction(D3DSIO_MOV, 2), position | (0xc << 16), Register(D3DSPR_TEMP, temp) | Identity,
        End,
    };
    out.insert(out.end(), std::begin(shifted), std::end(shifted));
    return result;
}

class Shaders {
public:
    struct Entry {
        IDirect3DVertexShader9* shader = nullptr;
        DWORD constant = 0;
    };

    void Reset()
    {
        for (const auto& [hash, entry] : patches_)
            if (entry.shader) IDirect3DVertexShader9_Release(entry.shader);
        patches_.clear();
        device_ = nullptr;
    }

    // The shifting copy of source, made once per shader; a shader that cannot take it gives no shader
    const Entry& Get(IDirect3DDevice9* device, IDirect3DVertexShader9* source, std::uint64_t hash)
    {
        if (device != device_) {
            Reset();
            device_ = device;
        }
        auto [entry, inserted] = patches_.try_emplace(hash);
        if (!inserted) return entry->second;
        UINT size = 0;
        if (FAILED(IDirect3DVertexShader9_GetFunction(source, nullptr, &size)) || !size || size > 65536 || size % sizeof(DWORD))
            return entry->second;
        std::vector<DWORD> original(size / sizeof(DWORD));
        if (FAILED(IDirect3DVertexShader9_GetFunction(source, original.data(), &size))) return entry->second;
        const auto patched = Link(original);
        if (patched.tokens.empty() ||
            FAILED(IDirect3DDevice9_CreateVertexShader(device, patched.tokens.data(), &entry->second.shader))) {
            entry->second = {};
            return entry->second;
        }
        entry->second.constant = patched.constant;
        return entry->second;
    }

private:
    std::unordered_map<std::uint64_t, Entry> patches_;
    IDirect3DDevice9* device_ = nullptr;
};

} // namespace vertex_jitter
