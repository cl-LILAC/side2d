#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace side2::ui {

struct DecodedImage {
  uint32_t id{};
  uint32_t width{};
  uint32_t height{};
  uint64_t generation{};
  std::vector<uint8_t> rgba;
};

struct ImageInfo {
  uint32_t id{};
  uint32_t width{};
  uint32_t height{};
  bool ok{};
  std::string error;
};

// Bounded LRU RGBA8 image decoder & cache (PNG, JPEG, GIF, BMP, TGA via stb_image).
// Decoded pixel buffers are consumed by GfxBackend to upload Vulkan textures on demand.
class ImageCache {
  struct Impl;
  std::unique_ptr<Impl> impl;

public:
  static constexpr size_t max_entries = 64;
  static constexpr size_t max_bytes = 64 * 1024 * 1024;
  static constexpr uint32_t max_dimension = 1280;

  ImageCache();
  ~ImageCache();
  ImageCache(const ImageCache &) = delete;
  ImageCache &operator=(const ImageCache &) = delete;

  ImageInfo load_file(const std::string &path);
  ImageInfo load_bytes(const std::string &key, std::string_view raw_bytes);
  ImageInfo load_base64(const std::string &key, std::string_view b64_data);
  ImageInfo info(const std::string &key) const;

  const DecodedImage *get(uint32_t id) const;
  std::vector<uint32_t> take_evicted();
};

} // namespace side2::ui
