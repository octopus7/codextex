#pragma once

#include <array>
#include <cstdint>

namespace codextex {

struct Vec2 {
    float x{};
    float y{};
};

struct Vec3 {
    float x{};
    float y{};
    float z{};
};

struct Vertex {
    Vec3 position;
    Vec3 normal;
    Vec2 uv;
    std::uint32_t triangleId{};
    std::array<std::uint8_t, 4> color{255, 255, 255, 255};
};

} // namespace codextex
