#include "daemon/image_upload.hpp"
#include "daemon/crypto.hpp"
#include "shared/io.hpp"
#include <algorithm>
#include <cerrno>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <png.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

namespace side2 {
namespace {
constexpr size_t max_files = 128;
constexpr size_t max_total = 64 * 1024 * 1024;
constexpr time_t lifetime = 24 * 60 * 60;

void check_cancelled(std::stop_token cancel) {
  if (cancel.stop_requested())
    throw Problem(ErrorCode::Io, "image upload cancelled");
}

// Clients render a single still image. Check the envelope before passing
// pixels to libpng, including the end marker that the simplified API can skip.
void validate_png(std::string_view bytes) {
  if (bytes.size() > max_upload_bytes)
    throw Problem(ErrorCode::Limit, "PNG exceeds 2 MiB");
  auto invalid = [] { throw Problem(ErrorCode::Invalid, "invalid PNG image"); };
  if (!bytes.starts_with("\x89PNG\r\n\x1a\n"))
    invalid();
  size_t offset = 8;
  for (size_t chunks = 0;; ++chunks) {
    if (chunks >= 4096 || bytes.size() - offset < 12)
      invalid();
    auto chunk = bytes.substr(offset);
    size_t size =
        png_get_uint_32(reinterpret_cast<png_const_bytep>(chunk.data()));
    auto type = chunk.substr(4, 4);
    // No animations or compressed ancillary data. Do not ask a decoder
    // to expand a color profile or text chunks for a phone screenshot.
    if (size > chunk.size() - 12 || type == "acTL" || type == "fcTL" ||
        type == "fdAT" || type == "iCCP" || type == "zTXt" || type == "iTXt")
      invalid();
    auto *data = reinterpret_cast<png_const_bytep>(chunk.data() + 4);
    if (crc32(0, data, static_cast<uInt>(size + 4)) !=
        png_get_uint_32(data + 4 + size))
      invalid();
    offset += size + 12;
    if (type == "IEND") {
      if (offset != bytes.size() ||
          chunk != std::string_view("\0\0\0\0IEND\xae\x42\x60\x82", 12))
        invalid();
      break;
    }
  }

  png_image image{};
  image.version = PNG_IMAGE_VERSION;
  struct Cleanup {
    png_image *p;
    ~Cleanup() { png_image_free(p); }
  } cleanup{&image};
  if (!png_image_begin_read_from_memory(&image, bytes.data(), bytes.size()))
    invalid();
  if (image.width > 4096 || image.height > 4096 ||
      uint64_t(image.width) * image.height > 4 * 1024 * 1024)
    throw Problem(ErrorCode::Limit, "PNG dimensions exceed upload limits");
  image.format = PNG_FORMAT_RGBA;
  std::vector<png_byte> pixels(PNG_IMAGE_SIZE(image));
  if (!png_image_finish_read(&image, nullptr, pixels.data(), 0, nullptr) ||
      image.warning_or_error)
    invalid();
}

bool generated_name(std::string_view name) {
  auto sep = name.find('-');
  return name.starts_with('s') && sep >= 2 && sep <= 21 &&
         name.find_first_not_of("0123456789", 1) == sep &&
         name.size() == sep + 37 && name.ends_with(".png") &&
         name.find_first_not_of("0123456789abcdef", sep + 1) == sep + 33;
}

// This directory belongs to one daemon state root. The existing state lock
// and the single file worker serialize expiry, quota checks and writes.
void reserve_space(const std::string &dir, int fd, size_t incoming) {
  size_t total = incoming, count = 0, scanned = 0;
  auto cutoff = std::time(nullptr) - lifetime;
  for (const auto &entry : std::filesystem::directory_iterator(dir)) {
    if (++scanned > 512)
      throw Problem(ErrorCode::Limit, "image upload directory needs cleanup");
    auto name = entry.path().filename().string();
    if (!generated_name(name))
      continue;
    struct stat st{};
    if (fstatat(fd, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) < 0) {
      if (errno == ENOENT)
        continue;
      throw Problem(ErrorCode::Io, "cannot inspect previous uploads");
    }
    if (!S_ISREG(st.st_mode) || st.st_uid != geteuid())
      continue;
    if (st.st_mtime <= cutoff && unlinkat(fd, name.c_str(), 0) == 0)
      continue;
    ++count;
    total += std::min<size_t>(st.st_size, max_total);
  }
  if (count >= max_files || total > max_total)
    throw Problem(ErrorCode::Limit, image_storage_full);
}
} // namespace

ImageUploaded store_image_upload(const std::string &state_dir,
                                 const ImageUpload &request,
                                 std::stop_token cancel) {
  check_cancelled(cancel);
  validate_png(request.png);
  check_cancelled(cancel);
  std::string dir = "/tmp/side2-images-" + std::to_string(geteuid()) + "-" +
                    crypto::sha256_hex(state_dir).substr(0, 12);
  private_directory(dir);
  Fd root(open(dir.c_str(), O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC | O_RDONLY));
  if (root.fd < 0)
    throw Problem(ErrorCode::Io, "cannot open private upload directory");
  reserve_space(dir, root.fd, request.png.size());
  auto name = "s" + std::to_string(request.session_id.value) + "-" +
              crypto::random_hex(16) + ".png";
  Fd file(openat(root.fd, name.c_str(),
                 O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
  if (file.fd < 0)
    throw Problem(ErrorCode::Io, "cannot create private upload");
  try {
    std::string_view left = request.png;
    while (!left.empty()) {
      check_cancelled(cancel);
      ssize_t n = write(file.fd, left.data(), left.size());
      if (n < 0 && errno == EINTR)
        continue;
      if (n <= 0)
        throw Problem(ErrorCode::Io, "cannot store image");
      left.remove_prefix(size_t(n));
    }
    if (close(std::exchange(file.fd, -1)) != 0)
      throw Problem(ErrorCode::Io, "cannot finish image upload");
    check_cancelled(cancel);
    return {request.session_id, dir + "/" + name, uint32_t(request.png.size())};
  } catch (...) {
    unlinkat(root.fd, name.c_str(), 0);
    throw;
  }
}
} // namespace side2
