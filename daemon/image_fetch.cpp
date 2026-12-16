#include "daemon/image_fetch.hpp"
#include "shared/io.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <optional>
#include <sys/stat.h>
#include <unistd.h>

namespace side2 {
namespace {
namespace fs = std::filesystem;

fs::path daemon_home() {
  const char *env = getenv("HOME");
  std::error_code ec;
  if (env && fs::path(env).is_absolute()) {
    auto home = fs::canonical(env, ec);
    if (!ec)
      return home;
  }
  throw Problem(ErrorCode::Io, "daemon HOME unavailable");
}

uint64_t file_mtime_ms(const struct stat &st) {
  return st.st_mtim.tv_sec < 0 ? 0
                               : uint64_t(st.st_mtim.tv_sec) * 1000 +
                                     st.st_mtim.tv_nsec / 1000000;
}

bool inside(const fs::path &path, const fs::path &root) {
  auto rel = path.lexically_relative(root);
  return !rel.empty() && rel != "." && *rel.begin() != "..";
}

bool is_allowed_image_path(const fs::path &real, const fs::path &home,
                           const fs::path &tmp_root,
                           const fs::path &var_tmp_root,
                           const std::optional<fs::path> &cwd_root) {
  for (const char *forbidden : {"/etc", "/proc", "/sys", "/dev"}) {
    fs::path fp(forbidden);
    if (real == fp || inside(real, fp))
      return false;
  }
  bool in_root = inside(real, home) || inside(real, tmp_root) ||
                 inside(real, var_tmp_root) ||
                 (cwd_root && inside(real, *cwd_root));
  if (!in_root)
    return false;
  if (inside(real, home)) {
    static constexpr std::array<const char *, 11> sensitive = {
        ".ssh",           ".gnupg", ".aws",    ".kube",
        ".docker",        ".netrc", ".npmrc",  ".pypirc",
        ".git-credentials", ".password-store", ".pki"};
    auto rel = real.lexically_relative(home);
    if (!rel.empty()) {
      auto first = rel.begin()->string();
      for (const char *s : sensitive)
        if (first == s)
          return false;
    }
    auto keyrings = home / ".local/share/keyrings";
    if (real == keyrings || inside(real, keyrings))
      return false;
  }
  return true;
}

} // namespace

std::string sniff_image_mime(std::string_view bytes) {
  if (bytes.size() >= 8 &&
      std::memcmp(bytes.data(), "\x89PNG\r\n\x1a\n", 8) == 0)
    return "image/png";
  if (bytes.size() >= 3 && uint8_t(bytes[0]) == 0xff &&
      uint8_t(bytes[1]) == 0xd8 && uint8_t(bytes[2]) == 0xff)
    return "image/jpeg";
  if (bytes.size() >= 6 &&
      (bytes.substr(0, 6) == "GIF87a" || bytes.substr(0, 6) == "GIF89a"))
    return "image/gif";
  if (bytes.size() >= 2 && bytes[0] == 'B' && bytes[1] == 'M')
    return "image/bmp";
  if (bytes.size() >= 12 && bytes.substr(0, 4) == "RIFF" &&
      bytes.substr(8, 4) == "WEBP")
    return "image/webp";
  return {};
}

ImageData fetch_image(const ImageFetch &m) {
  if (m.path.empty() || m.path.size() > 4096 ||
      m.path.find('\0') != std::string::npos)
    throw Problem(ErrorCode::Invalid, "invalid image path");
  if (m.cwd.size() > 4096 || m.cwd.find('\0') != std::string::npos)
    throw Problem(ErrorCode::Invalid, "invalid image cwd");

  std::string raw = m.path;
  if (raw.starts_with("file://"))
    raw.erase(0, 7);
  if (raw.empty())
    throw Problem(ErrorCode::Invalid, "empty image path");

  auto home = daemon_home();
  std::error_code root_ec;
  fs::path tmp_root = fs::canonical("/tmp", root_ec);
  if (root_ec)
    tmp_root = "/tmp";
  root_ec.clear();
  fs::path var_tmp_root = fs::canonical("/var/tmp", root_ec);
  if (root_ec)
    var_tmp_root = "/var/tmp";

  std::optional<fs::path> cwd_root;
  if (!m.cwd.empty()) {
    std::error_code cwd_ec;
    auto canon_cwd = fs::canonical(m.cwd, cwd_ec);
    if (!cwd_ec && (canon_cwd == home || inside(canon_cwd, home) ||
                    canon_cwd == tmp_root || inside(canon_cwd, tmp_root) ||
                    canon_cwd == var_tmp_root ||
                    inside(canon_cwd, var_tmp_root))) {
      cwd_root = std::move(canon_cwd);
    }
  }

  fs::path candidate;
  if (raw == "~" || raw.starts_with("~/")) {
    candidate = raw.size() > 2 ? home / raw.substr(2) : home;
  } else {
    fs::path p(raw);
    if (p.is_absolute()) {
      candidate = std::move(p);
    } else if (!m.cwd.empty()) {
      fs::path base(m.cwd);
      if (!base.is_absolute())
        throw Problem(ErrorCode::Invalid, "image cwd must be absolute");
      candidate = base / p;
    } else {
      throw Problem(ErrorCode::Invalid, "image path must be absolute");
    }
  }

  std::error_code ec;
  auto weak = fs::weakly_canonical(candidate, ec);
  if (ec)
    throw Problem(ErrorCode::Invalid, "cannot resolve image path");
  if (!is_allowed_image_path(weak, home, tmp_root, var_tmp_root, cwd_root))
    throw Problem(ErrorCode::Invalid, "image path outside allowed roots");

  auto real = fs::canonical(candidate, ec);
  if (ec) {
    if (ec == std::errc::no_such_file_or_directory)
      throw Problem(ErrorCode::Missing, "image file not found");
    if (ec == std::errc::too_many_symbolic_link_levels ||
        ec == std::errc::not_a_directory ||
        ec == std::errc::filename_too_long)
      throw Problem(ErrorCode::Invalid, "invalid image path");
    throw Problem(ErrorCode::Io,
                  "cannot canonicalize image path: " + ec.message());
  }
  if (!is_allowed_image_path(real, home, tmp_root, var_tmp_root, cwd_root))
    throw Problem(ErrorCode::Invalid, "image path outside allowed roots");

  constexpr uint32_t default_image_max_bytes = 2 * 1024 * 1024;
  constexpr uint32_t min_image_max_bytes = 1024;
  constexpr uint32_t max_image_max_bytes = 4 * 1024 * 1024;
  uint32_t limit = m.max_bytes == 0
                       ? default_image_max_bytes
                       : std::clamp(m.max_bytes, min_image_max_bytes,
                                    max_image_max_bytes);

  struct stat st {};
  if (lstat(real.c_str(), &st) < 0) {
    int e = errno;
    auto code = e == ENOENT ? ErrorCode::Missing
                : e == ELOOP || e == ENOTDIR || e == ENAMETOOLONG
                    ? ErrorCode::Invalid
                    : ErrorCode::Io;
    throw Problem(code, std::string("stat image: ") + strerror(e));
  }
  if (!S_ISREG(st.st_mode))
    throw Problem(ErrorCode::Invalid, "expected regular image file");

  Fd fd(open(real.c_str(),
             O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY));
  if (fd.fd < 0) {
    int e = errno;
    auto code = e == ENOENT ? ErrorCode::Missing
                : e == ELOOP || e == ENOTDIR || e == ENAMETOOLONG || e == ENXIO
                    ? ErrorCode::Invalid
                    : ErrorCode::Io;
    throw Problem(code, std::string("open image: ") + strerror(e));
  }
  if (fstat(fd.fd, &st) < 0)
    throw Problem(ErrorCode::Io,
                  std::string("fstat image: ") + strerror(errno));
  if (!S_ISREG(st.st_mode))
    throw Problem(ErrorCode::Invalid, "expected regular image file");
  if (st.st_size < 0 || uint64_t(st.st_size) > limit)
    throw Problem(ErrorCode::Limit, "image file exceeds max_bytes");

  std::string bytes;
  bytes.reserve(size_t(st.st_size));
  char buf[16384];
  for (;;) {
    auto n = read(fd.fd, buf, sizeof buf);
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0)
      throw Problem(ErrorCode::Io,
                    std::string("read image: ") + strerror(errno));
    if (n == 0)
      break;
    if (bytes.size() + size_t(n) > limit)
      throw Problem(ErrorCode::Limit, "image file exceeds max_bytes");
    bytes.append(buf, size_t(n));
  }

  auto mime = sniff_image_mime(bytes);
  if (mime.empty())
    throw Problem(ErrorCode::Invalid, "not a supported image file");

  return ImageData{real.string(), std::move(mime), std::move(bytes),
                   file_mtime_ms(st)};
}

} // namespace side2
