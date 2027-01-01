#pragma once

#include "fsr_live_input.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <stdexcept>
#include <vector>

namespace fsr_live {

using Row = std::array<double, 4>;
using Matrix = std::array<Row, 4>;

inline Matrix Inverse(Matrix matrix)
{
    Matrix result{};
    for (unsigned i = 0; i < 4; ++i) result[i][i] = 1;
    for (unsigned col = 0; col < 4; ++col) {
        unsigned pivot = col;
        for (unsigned row = col + 1; row < 4; ++row) {
            if (std::abs(matrix[row][col]) > std::abs(matrix[pivot][col])) pivot = row;
        }
        if (std::abs(matrix[pivot][col]) <= 1e-12) throw std::runtime_error("Singular camera matrix");
        std::swap(matrix[col], matrix[pivot]);
        std::swap(result[col], result[pivot]);
        const double scale = matrix[col][col];
        for (unsigned i = 0; i < 4; ++i) {
            matrix[col][i] /= scale;
            result[col][i] /= scale;
        }
        for (unsigned row = 0; row < 4; ++row) {
            if (row == col) continue;
            const double factor = matrix[row][col];
            for (unsigned i = 0; i < 4; ++i) {
                matrix[row][i] -= factor * matrix[col][i];
                result[row][i] -= factor * result[col][i];
            }
        }
    }
    return result;
}

inline Matrix Multiply(const Matrix& left, const Matrix& right)
{
    Matrix result{};
    for (unsigned row = 0; row < 4; ++row) {
        for (unsigned col = 0; col < 4; ++col) {
            for (unsigned i = 0; i < 4; ++i) result[row][col] += left[row][i] * right[i][col];
        }
    }
    return result;
}

inline double Dot3(const Row& a, const Row& b)
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

struct Camera {
    Matrix viewProjection;
    double zFromW;
    double zIntercept;
    double nearPlane;
    double farPlane;
    double verticalFov;
};

inline Camera RecoverCamera(const CameraConstants& source)
{
    Matrix objectToClip{}, objectToWorld{};
    objectToWorld[3][3] = 1;
    for (unsigned row = 0; row < 4; ++row) {
        for (unsigned col = 0; col < 4; ++col) {
            objectToClip[row][col] = source.objectToClip[row][col];
            if (row < 3) objectToWorld[row][col] = source.objectToWorld[row][col];
            if (!std::isfinite(objectToClip[row][col]) || !std::isfinite(objectToWorld[row][col])) {
                throw std::runtime_error("Non-finite camera constants");
            }
        }
    }
    const Matrix worldToClip = Multiply(objectToClip, Inverse(objectToWorld));
    const auto& y = worldToClip[1];
    const auto& z = worldToClip[2];
    const auto& w = worldToClip[3];
    const double forwardSquared = Dot3(w, w);
    if (forwardSquared <= 1e-12) throw std::runtime_error("Expected a perspective camera");
    const double zFromW = Dot3(z, w) / forwardSquared;
    const double zIntercept = z[3] - zFromW * w[3];
    Row zResidual{}, vertical{};
    const double yFromW = Dot3(y, w) / forwardSquared;
    for (unsigned i = 0; i < 3; ++i) {
        zResidual[i] = z[i] - zFromW * w[i];
        vertical[i] = y[i] - yFromW * w[i];
    }
    const double verticalLength = std::sqrt(Dot3(vertical, vertical));
    if (zFromW < 1 - 1e-6 || zIntercept >= 0 || Dot3(zResidual, zResidual) > 1e-8 || verticalLength <= 1e-8) {
        throw std::runtime_error("Unsupported D3D perspective depth");
    }
    const double forward = std::sqrt(forwardSquared);
    const double nearPlane = -zIntercept / (zFromW * forward);
    const double farPlane = std::abs(zFromW - 1) <= 1e-6 ? 0 : -zIntercept / ((zFromW - 1) * forward);
    return {worldToClip, zFromW, zIntercept, nearPlane, farPlane, 2 * std::atan2(forward, verticalLength)};
}

inline bool CanReproject(const Camera& current, const Camera& previous)
{
    const auto close = [](double x, double y) { return std::abs(x - y) <= 0.01 * std::max(x, y); };
    if (!close(current.nearPlane, previous.nearPlane) || !close(current.farPlane, previous.farPlane)) return false;

    // Both motion vectors and DXR use the previous projection, including its
    // focal length. Keep them through animated zoom in either direction.
    // Treat a single step losing over 20% of the wider view height as a cut.
    const double now = std::tan(0.5 * current.verticalFov);
    const double before = std::tan(0.5 * previous.verticalFov);
    return std::min(now, before) >= 0.8 * std::max(now, before);
}

struct DecodedFrame {
    std::vector<std::uint32_t> color;
    std::vector<float> depth;
    std::vector<std::array<float, 2>> motion;

    DecodedFrame(std::uint32_t width, std::uint32_t height) : color(std::size_t(width) * height),
        depth(color.size()), motion(color.size()) {}

    void Decode(const Input& input, const std::byte* pixels, unsigned frame, const Camera& camera, const Camera* previous)
    {
        const double scale = input.camera[frame].clipDepthScale;
        if (!std::isfinite(scale) || scale <= 0) throw std::runtime_error("Invalid packed depth scale");
        const double clipScale = scale / (255 * 65536);
        const auto* scene = reinterpret_cast<const std::uint8_t*>(pixels + FrameOffset(input, frame));
        const auto* packed = scene + ImageBytes(input);
        const double width = input.width, height = input.height;
        const Matrix reproject = previous ? Multiply(previous->viewProjection, Inverse(camera.viewProjection)) : Matrix{};
        std::size_t validDepth = 0;
        for (std::uint32_t y = 0; y < input.height; ++y) {
            const double ndcY = 1 - y * (2 / height);
            for (std::uint32_t x = 0; x < input.width; ++x) {
                const std::size_t i = std::size_t(y) * input.width + x;
                const std::size_t raw = 4 * i;
                color[i] = 0xff000000u | (std::uint32_t(scene[raw]) << 16) | (std::uint32_t(scene[raw + 1]) << 8) | scene[raw + 2];
                const std::uint32_t code = (std::uint32_t(packed[raw + 2]) << 16) | (std::uint32_t(packed[raw + 1]) << 8) | packed[raw];
                const double clipZ = code * clipScale;
                const double clipW = (clipZ - camera.zIntercept) / camera.zFromW;
                const double z = clipW > 0 ? clipZ / clipW : 0;
                const bool valid = code && clipW > 0 && z >= 0 && z <= 1;
                depth[i] = valid ? static_cast<float>(z) : 1.0f;
                motion[i] = {};
                validDepth += valid;
                if (!previous) continue;

                // Match the integer pixel centers and FLOAT depth of the captured D3D9 frame. A pixel without depth
                // is the point at infinity on its ray, NDC z = zFromW, as in fsr_prepare.hlsl.
                const double ndcX = x * (2 / width) - 1;
                const double ndcZ = valid ? double(depth[i]) : camera.zFromW;
                const auto project = [&](const Row& row) { return row[0] * ndcX + row[1] * ndcY + row[2] * ndcZ + row[3]; };
                const double oldW = project(reproject[3]);
                if (oldW <= 1e-6) continue;
                const double oldX = (project(reproject[0]) / oldW + 1) * (width / 2);
                const double oldY = (1 - project(reproject[1]) / oldW) * (height / 2);
                motion[i] = {static_cast<float>(std::clamp(oldX - x, -width, width)),
                    static_cast<float>(std::clamp(oldY - y, -height, height))};
            }
        }
        if (!validDepth) throw std::runtime_error("No valid geometry in packed depth");
    }
};

} // namespace fsr_live
