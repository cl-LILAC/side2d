#include "client/gfx/image_cache.hpp"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_HDR
#define STBI_NO_PIC
#define STBI_NO_PNM
#include "stb_image.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <fstream>
#include <list>
#include <mutex>
#include <sys/stat.h>
#include <unordered_map>

namespace side2::ui {
namespace {

constexpr size_t kMaxFileBytes = 16 * 1024 * 1024;
constexpr uint64_t kMaxDecodePixels = 64ULL * 1024 * 1024;
constexpr size_t kNegativeEntryBytes = 256;

std::vector<uint8_t> downscale_rgba(const uint8_t *src, uint32_t sw,
                                    uint32_t sh, uint32_t dw, uint32_t dh) {
  std::vector<uint8_t> dst(size_t(dw) * dh * 4);
  const double scale_x = double(sw) / double(dw);
  const double scale_y = double(sh) / double(dh);
  for (uint32_t dy = 0; dy < dh; ++dy) {
    const double sy0 = double(dy) * scale_y;
    const double sy1 = double(dy + 1) * scale_y;
    const uint32_t iy0 = std::min(uint32_t(std::floor(sy0)), sh - 1);
    const uint32_t iy1 =
        std::min(uint32_t(std::max(0.0, std::ceil(sy1) - 1.0)), sh - 1);
    for (uint32_t dx = 0; dx < dw; ++dx) {
      const double sx0 = double(dx) * scale_x;
      const double sx1 = double(dx + 1) * scale_x;
      const uint32_t ix0 = std::min(uint32_t(std::floor(sx0)), sw - 1);
      const uint32_t ix1 =
          std::min(uint32_t(std::max(0.0, std::ceil(sx1) - 1.0)), sw - 1);
      double sum_w = 0.0;
      double sum_a = 0.0;
      double sum_r = 0.0;
      double sum_g = 0.0;
      double sum_b = 0.0;
      for (uint32_t iy = iy0; iy <= iy1; ++iy) {
        const double wy =
            std::min(sy1, double(iy + 1)) - std::max(sy0, double(iy));
        if (wy <= 0.0)
          continue;
        const uint8_t *row = src + size_t(iy) * sw * 4;
        for (uint32_t ix = ix0; ix <= ix1; ++ix) {
          const double wx =
              std::min(sx1, double(ix + 1)) - std::max(sx0, double(ix));
          if (wx <= 0.0)
            continue;
          const double w = wx * wy;
          const uint8_t *px = row + size_t(ix) * 4;
          const double a = double(px[3]);
          const double wa = w * a;
          sum_w += w;
          sum_a += wa;
          sum_r += wa * double(px[0]);
          sum_g += wa * double(px[1]);
          sum_b += wa * double(px[2]);
        }
      }
      uint8_t *out = dst.data() + (size_t(dy) * dw + dx) * 4;
      if (sum_w <= 0.0 || sum_a <= 0.0) {
        out[0] = out[1] = out[2] = out[3] = 0;
      } else {
        auto clamp_u8 = [](double v) -> uint8_t {
          return uint8_t(std::clamp(std::lround(v), 0L, 255L));
        };
        out[0] = clamp_u8(sum_r / sum_a);
        out[1] = clamp_u8(sum_g / sum_a);
        out[2] = clamp_u8(sum_b / sum_a);
        out[3] = clamp_u8(sum_a / sum_w);
      }
    }
  }
  return dst;
}

bool decode_base64_payload(std::string_view input, std::string &out,
                           std::string &error) {
  auto is_ws = [](unsigned char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
  };
  while (!input.empty() && is_ws(static_cast<unsigned char>(input.front())))
    input.remove_prefix(1);
  if (input.size() >= 5 &&
      (input[0] == 'd' || input[0] == 'D') &&
      (input[1] == 'a' || input[1] == 'A') &&
      (input[2] == 't' || input[2] == 'T') &&
      (input[3] == 'a' || input[3] == 'A') && input[4] == ':') {
    size_t comma = input.find(',');
    if (comma == std::string_view::npos) {
      error = "malformed data URI";
      return false;
    }
    input.remove_prefix(comma + 1);
  }

  static constexpr std::array<int8_t, 256> kDecTable = [] {
    std::array<int8_t, 256> t{};
    t.fill(-1);
    for (int i = 0; i < 26; ++i) {
      t[size_t('A' + i)] = int8_t(i);
      t[size_t('a' + i)] = int8_t(26 + i);
    }
    for (int i = 0; i < 10; ++i)
      t[size_t('0' + i)] = int8_t(52 + i);
    t[size_t('+')] = 62;
    t[size_t('-')] = 62;
    t[size_t('/')] = 63;
    t[size_t('_')] = 63;
    return t;
  }();

  out.clear();
  out.reserve(std::min<size_t>((input.size() / 4) * 3 + 3, kMaxFileBytes));

  uint32_t acc = 0;
  int bits = 0;
  bool seen_pad = false;
  for (unsigned char c : input) {
    if (is_ws(c))
      continue;
    if (c == '=') {
      seen_pad = true;
      continue;
    }
    if (seen_pad) {
      error = "invalid base64 padding";
      return false;
    }
    int8_t v = kDecTable[c];
    if (v < 0) {
      error = "invalid base64 character";
      return false;
    }
    acc = (acc << 6) | uint32_t(v);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      if (out.size() >= kMaxFileBytes) {
        error = "decoded image exceeds 16 MiB limit";
        return false;
      }
      out.push_back(static_cast<char>((acc >> bits) & 0xFFu));
    }
  }
  if (out.empty()) {
    error = "empty base64 image data";
    return false;
  }
  return true;
}

} // namespace

struct ImageCache::Impl {
  struct Entry {
    std::string key;
    bool is_file{};
    bool file_existed{};
    int64_t mtime_ns{};
    uint64_t file_size{};
    bool ok{};
    std::string error;
    DecodedImage image;
    size_t bytes{};
    std::list<std::string>::iterator lru_it;
  };

  mutable std::mutex mu;
  std::list<std::string> lru;
  std::unordered_map<std::string, Entry> by_key;
  std::unordered_map<uint32_t, std::string> key_by_id;
  std::vector<uint32_t> evicted_ids;
  size_t total_bytes{};
  uint32_t next_id{1};
  uint64_t next_gen{0};

  static ImageInfo to_info(const Entry &e) {
    return ImageInfo{e.image.id, e.image.width, e.image.height, e.ok, e.error};
  }

  void touch_locked(Entry &e) {
    lru.splice(lru.begin(), lru, e.lru_it);
    e.lru_it = lru.begin();
  }

  uint32_t alloc_id_locked() {
    uint32_t id = next_id++;
    if (next_id == 0)
      next_id = 1;
    if (id == 0)
      id = next_id++;
    return id;
  }

  void evict_if_needed_locked() {
    while ((by_key.size() > max_entries || total_bytes > max_bytes) &&
           lru.size() > 1) {
      const std::string &victim_key = lru.back();
      auto vit = by_key.find(victim_key);
      if (vit != by_key.end()) {
        if (total_bytes >= vit->second.bytes)
          total_bytes -= vit->second.bytes;
        else
          total_bytes = 0;
        if (vit->second.image.id != 0) {
          evicted_ids.push_back(vit->second.image.id);
          key_by_id.erase(vit->second.image.id);
        }
        by_key.erase(vit);
      }
      lru.pop_back();
    }
  }

  Entry &upsert_slot_locked(const std::string &key) {
    auto it = by_key.find(key);
    if (it != by_key.end()) {
      touch_locked(it->second);
      return it->second;
    }
    lru.push_front(key);
    auto [ins, _] = by_key.emplace(key, Entry{});
    ins->second.key = key;
    ins->second.lru_it = lru.begin();
    return ins->second;
  }

  ImageInfo store_error_locked(const std::string &key, bool is_file,
                               bool file_existed, int64_t mtime_ns,
                               uint64_t file_size, std::string error) {
    if (error.empty())
      error = "image load failed";
    Entry &e = upsert_slot_locked(key);
    if (total_bytes >= e.bytes)
      total_bytes -= e.bytes;
    else
      total_bytes = 0;
    if (e.image.id != 0) {
      evicted_ids.push_back(e.image.id);
      key_by_id.erase(e.image.id);
    }
    e.is_file = is_file;
    e.file_existed = file_existed;
    e.mtime_ns = mtime_ns;
    e.file_size = file_size;
    e.ok = false;
    e.error = std::move(error);
    e.image = DecodedImage{};
    e.bytes = kNegativeEntryBytes;
    total_bytes += e.bytes;
    evict_if_needed_locked();
    return to_info(e);
  }

  ImageInfo decode_and_store_locked(const std::string &key,
                                    std::string_view raw_bytes, bool is_file,
                                    bool file_existed, int64_t mtime_ns,
                                    uint64_t tracked_size) {
    if (raw_bytes.empty()) {
      return store_error_locked(key, is_file, file_existed, mtime_ns,
                                tracked_size, "empty image data");
    }
    if (raw_bytes.size() > kMaxFileBytes) {
      return store_error_locked(key, is_file, file_existed, mtime_ns,
                                tracked_size, "image exceeds 16 MiB limit");
    }

    const auto *data = reinterpret_cast<const stbi_uc *>(raw_bytes.data());
    const int len = static_cast<int>(raw_bytes.size());
    int iw = 0, ih = 0, icomp = 0;
    if (!stbi_info_from_memory(data, len, &iw, &ih, &icomp)) {
      const char *reason = stbi_failure_reason();
      return store_error_locked(key, is_file, file_existed, mtime_ns,
                                tracked_size,
                                reason ? reason : "unsupported image format");
    }
    if (iw <= 0 || ih <= 0 ||
        uint64_t(iw) * uint64_t(ih) > kMaxDecodePixels) {
      return store_error_locked(key, is_file, file_existed, mtime_ns,
                                tracked_size, "image dimensions out of range");
    }

    int w = 0, h = 0, comp = 0;
    stbi_uc *pixels = stbi_load_from_memory(data, len, &w, &h, &comp, 4);
    if (!pixels || w <= 0 || h <= 0) {
      if (pixels)
        stbi_image_free(pixels);
      const char *reason = stbi_failure_reason();
      return store_error_locked(key, is_file, file_existed, mtime_ns,
                                tracked_size,
                                reason ? reason : "image decode failed");
    }

    uint32_t out_w = static_cast<uint32_t>(w);
    uint32_t out_h = static_cast<uint32_t>(h);
    std::vector<uint8_t> rgba;
    if (out_w > max_dimension || out_h > max_dimension) {
      const double scale = std::min(double(max_dimension) / double(out_w),
                                    double(max_dimension) / double(out_h));
      const uint32_t nw = std::clamp<uint32_t>(
          uint32_t(std::lround(double(out_w) * scale)), 1u, max_dimension);
      const uint32_t nh = std::clamp<uint32_t>(
          uint32_t(std::lround(double(out_h) * scale)), 1u, max_dimension);
      rgba = downscale_rgba(pixels, out_w, out_h, nw, nh);
      out_w = nw;
      out_h = nh;
    } else {
      const size_t nbytes = size_t(out_w) * out_h * 4;
      rgba.resize(nbytes);
      std::memcpy(rgba.data(), pixels, nbytes);
    }
    stbi_image_free(pixels);

    Entry &e = upsert_slot_locked(key);
    if (total_bytes >= e.bytes)
      total_bytes -= e.bytes;
    else
      total_bytes = 0;

    uint32_t id = e.image.id;
    if (id == 0) {
      id = alloc_id_locked();
      key_by_id[id] = key;
    }
    e.is_file = is_file;
    e.file_existed = file_existed;
    e.mtime_ns = mtime_ns;
    e.file_size = tracked_size;
    e.ok = true;
    e.error.clear();
    e.image.id = id;
    e.image.width = out_w;
    e.image.height = out_h;
    e.image.generation = ++next_gen;
    e.image.rgba = std::move(rgba);
    e.bytes = e.image.rgba.size();
    total_bytes += e.bytes;
    evict_if_needed_locked();
    return to_info(e);
  }
};

ImageCache::ImageCache() : impl(std::make_unique<Impl>()) {}
ImageCache::~ImageCache() = default;

ImageInfo ImageCache::load_file(const std::string &path) {
  std::lock_guard<std::mutex> lock(impl->mu);
  if (path.empty() || path.find('\0') != std::string::npos)
    return ImageInfo{0, 0, 0, false, "invalid image path"};

  struct stat st {};
  if (::stat(path.c_str(), &st) != 0) {
    const int err = errno;
    auto it = impl->by_key.find(path);
    if (it != impl->by_key.end() && it->second.is_file &&
        !it->second.file_existed && !it->second.ok) {
      impl->touch_locked(it->second);
      return Impl::to_info(it->second);
    }
    return impl->store_error_locked(path, true, false, 0, 0,
                                    std::strerror(err));
  }

  const int64_t mtime_ns = int64_t(st.st_mtim.tv_sec) * 1000000000LL +
                           int64_t(st.st_mtim.tv_nsec);
  const uint64_t file_size = st.st_size >= 0 ? uint64_t(st.st_size) : 0ULL;

  if (auto it = impl->by_key.find(path); it != impl->by_key.end()) {
    auto &e = it->second;
    if (e.is_file && e.file_existed && e.mtime_ns == mtime_ns &&
        e.file_size == file_size) {
      impl->touch_locked(e);
      return Impl::to_info(e);
    }
  }

  if (!S_ISREG(st.st_mode)) {
    return impl->store_error_locked(path, true, true, mtime_ns, file_size,
                                    "not a regular file");
  }
  if (st.st_size <= 0) {
    return impl->store_error_locked(path, true, true, mtime_ns, file_size,
                                    "empty image file");
  }
  if (file_size > kMaxFileBytes) {
    return impl->store_error_locked(path, true, true, mtime_ns, file_size,
                                    "image file exceeds 16 MiB limit");
  }

  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return impl->store_error_locked(path, true, true, mtime_ns, file_size,
                                    "cannot open image file");
  }
  std::string bytes(size_t(file_size), '\0');
  in.read(bytes.data(), std::streamsize(bytes.size()));
  const std::streamsize got = in.gcount();
  if (got <= 0) {
    return impl->store_error_locked(path, true, true, mtime_ns, file_size,
                                    "failed to read image file");
  }
  bytes.resize(size_t(got));
  return impl->decode_and_store_locked(path, bytes, true, true, mtime_ns,
                                       file_size);
}

ImageInfo ImageCache::load_bytes(const std::string &key,
                                 std::string_view raw_bytes) {
  std::lock_guard<std::mutex> lock(impl->mu);
  if (key.empty())
    return ImageInfo{0, 0, 0, false, "empty image cache key"};
  if (auto it = impl->by_key.find(key); it != impl->by_key.end()) {
    auto &e = it->second;
    if (e.ok || (!e.is_file && e.file_size == raw_bytes.size())) {
      impl->touch_locked(e);
      return Impl::to_info(e);
    }
  }
  return impl->decode_and_store_locked(key, raw_bytes, false, false, 0,
                                       raw_bytes.size());
}

ImageInfo ImageCache::load_base64(const std::string &key,
                                  std::string_view b64_data) {
  std::lock_guard<std::mutex> lock(impl->mu);
  if (key.empty())
    return ImageInfo{0, 0, 0, false, "empty image cache key"};
  if (auto it = impl->by_key.find(key); it != impl->by_key.end()) {
    auto &e = it->second;
    if (e.ok || (!e.is_file && e.file_size == b64_data.size())) {
      impl->touch_locked(e);
      return Impl::to_info(e);
    }
  }
  std::string decoded;
  std::string err;
  if (!decode_base64_payload(b64_data, decoded, err)) {
    return impl->store_error_locked(key, false, false, 0, b64_data.size(),
                                    std::move(err));
  }
  return impl->decode_and_store_locked(key, decoded, false, false, 0,
                                       b64_data.size());
}

ImageInfo ImageCache::info(const std::string &key) const {
  std::lock_guard<std::mutex> lock(impl->mu);
  auto it = impl->by_key.find(key);
  if (it == impl->by_key.end())
    return ImageInfo{};
  return Impl::to_info(it->second);
}

const DecodedImage *ImageCache::get(uint32_t id) const {
  if (!id)
    return nullptr;
  std::lock_guard<std::mutex> lock(impl->mu);
  auto kit = impl->key_by_id.find(id);
  if (kit == impl->key_by_id.end())
    return nullptr;
  auto it = impl->by_key.find(kit->second);
  if (it == impl->by_key.end() || !it->second.ok || it->second.image.id != id)
    return nullptr;
  return &it->second.image;
}

std::vector<uint32_t> ImageCache::take_evicted() {
  std::lock_guard<std::mutex> lock(impl->mu);
  std::vector<uint32_t> out;
  out.swap(impl->evicted_ids);
  return out;
}

} // namespace side2::ui
