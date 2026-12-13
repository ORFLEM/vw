#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "vw/scene.hpp"

namespace vw {

struct Frame {
  Frame(std::uint32_t width, std::uint32_t height, int fd,
        std::uint32_t stride, std::uint64_t modifier);
  std::uint32_t width;
  std::uint32_t height;
  int fd = -1;
  std::uint32_t stride = 0;
  std::uint64_t modifier = 0;
  bool shared_memory = false;
  // DRM fourcc of the pixels: AB24, or AB30/AB48 for deeper scenes.
  std::uint32_t drm_format = 0x34324241U;

  ~Frame();
  Frame(Frame&& other) noexcept;
  Frame& operator=(Frame&& other) noexcept;
  Frame(const Frame&) = delete;
  Frame& operator=(const Frame&) = delete;

};

class Renderer {
 public:
  Renderer();
  ~Renderer();
  Renderer(const Renderer&) = delete;
  Renderer& operator=(const Renderer&) = delete;

  Frame render(const Scene& scene) const;
  bool uses_shared_memory() const noexcept;

 private:
  struct State;
  State* state_;
};

}  // namespace vw
