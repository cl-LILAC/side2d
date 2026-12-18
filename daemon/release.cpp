#include "daemon/release.hpp"
#include "shared/io.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <mutex>
#include <nlohmann/json.hpp>
#include <openssl/bio.h>
#include <openssl/buffer.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <set>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace side2 {
namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;

constexpr size_t kMaxManifestBytes = 64 * 1024;
constexpr size_t kMaxTrustFileBytes = 2 * 1024 * 1024;
constexpr size_t kMaxKeysFileBytes = 512 * 1024;
constexpr size_t kMaxJsonDepth = 32;

struct BioDeleter {
  void operator()(BIO *p) const noexcept { BIO_free(p); }
};
struct EvpPkeyDeleter {
  void operator()(EVP_PKEY *p) const noexcept { EVP_PKEY_free(p); }
};
struct EvpPkeyCtxDeleter {
  void operator()(EVP_PKEY_CTX *p) const noexcept { EVP_PKEY_CTX_free(p); }
};
struct EvpMdCtxDeleter {
  void operator()(EVP_MD_CTX *p) const noexcept { EVP_MD_CTX_free(p); }
};

using BioPtr = std::unique_ptr<BIO, BioDeleter>;
using EvpPkeyPtr = std::unique_ptr<EVP_PKEY, EvpPkeyDeleter>;
using EvpPkeyCtxPtr = std::unique_ptr<EVP_PKEY_CTX, EvpPkeyCtxDeleter>;
using EvpMdCtxPtr = std::unique_ptr<EVP_MD_CTX, EvpMdCtxDeleter>;

std::string drain_openssl_errors() {
  std::string out;
  while (unsigned long err = ERR_get_error()) {
    char buf[256];
    ERR_error_string_n(err, buf, sizeof(buf));
    if (!out.empty())
      out += "; ";
    out += buf;
  }
  return out;
}

std::string bio_to_string(BIO *bio) {
  BUF_MEM *bptr = nullptr;
  BIO_get_mem_ptr(bio, &bptr);
  if (!bptr || !bptr->data || bptr->length == 0)
    return {};
  return std::string(bptr->data, bptr->length);
}

std::string strip_trailing_slashes(std::string path) {
  while (path.size() > 1 && path.back() == '/')
    path.pop_back();
  return path;
}

std::string trim_ascii(std::string_view sv) {
  size_t b = sv.find_first_not_of(" \t\r\n");
  if (b == std::string_view::npos)
    return {};
  size_t e = sv.find_last_not_of(" \t\r\n");
  return std::string(sv.substr(b, e - b + 1));
}

bool is_lower_hex_string(std::string_view s, size_t expected_len) {
  if (s.size() != expected_len)
    return false;
  for (char c : s) {
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
      return false;
  }
  return true;
}

bool is_valid_key_id(std::string_view key_id) {
  if (key_id.empty() || key_id.size() > 128)
    return false;
  for (char c : key_id) {
    unsigned char uc = static_cast<unsigned char>(c);
    bool ok = (uc >= 'a' && uc <= 'z') || (uc >= 'A' && uc <= 'Z') ||
              (uc >= '0' && uc <= '9') || uc == '-' || uc == '_' || uc == '.' ||
              uc == ':';
    if (!ok)
      return false;
  }
  return true;
}

bool is_valid_channel(std::string_view ch) {
  return ch == "stable" || ch == "canary";
}

bool is_valid_target_arch(std::string_view arch) {
  return arch == "x86_64" || arch == "aarch64";
}

bool is_valid_identifier(std::string_view s, size_t max_len) {
  if (s.empty() || s.size() > max_len || !valid_utf8(s))
    return false;
  for (char c : s) {
    if (c == '\0' || c == '\r' || c == '\n')
      return false;
  }
  return true;
}

void write_all_fd(int fd, std::span<const uint8_t> data,
                  const std::string &what) {
  size_t off = 0;
  while (off < data.size()) {
    ssize_t n = ::write(fd, data.data() + off, data.size() - off);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      throw Problem(ErrorCode::Io, what + ": " + std::strerror(errno));
    off += static_cast<size_t>(n);
  }
}

void sync_dir_best_effort(const fs::path &dir) {
  if (dir.empty())
    return;
  Fd dfd(::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
  if (dfd.fd >= 0)
    (void)::fsync(dfd.fd);
}

void write_file_atomic(const fs::path &path, std::string_view content,
                       mode_t mode) {
  fs::path parent = path.parent_path();
  if (!parent.empty()) {
    std::error_code ec;
    fs::create_directories(parent, ec);
    if (ec)
      throw Problem(ErrorCode::Io, "create_directories failed for " +
                                       parent.string() + ": " + ec.message());
  }

  std::string tmp_path = path.string() + ".tmp." + std::to_string(::getpid()) +
                         "." + crypto::random_hex(6);
  Fd fd(::open(tmp_path.c_str(),
               O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, mode));
  if (fd.fd < 0)
    throw Problem(ErrorCode::Io,
                  "open temp file " + tmp_path + ": " + std::strerror(errno));

  auto cleanup_and_throw = [&](const std::string &msg) {
    fd = Fd{};
    ::unlink(tmp_path.c_str());
    throw Problem(ErrorCode::Io, msg);
  };

  if (::fchmod(fd.fd, mode) < 0)
    cleanup_and_throw("fchmod " + tmp_path + ": " + std::strerror(errno));

  try {
    write_all_fd(
        fd.fd,
        std::span<const uint8_t>(
            reinterpret_cast<const uint8_t *>(content.data()), content.size()),
        "write " + tmp_path);
  } catch (const Problem &p) {
    cleanup_and_throw(p.what());
  }

  if (::fsync(fd.fd) < 0)
    cleanup_and_throw("fsync " + tmp_path + ": " + std::strerror(errno));

  int raw_fd = std::exchange(fd.fd, -1);
  if (::close(raw_fd) < 0) {
    ::unlink(tmp_path.c_str());
    throw Problem(ErrorCode::Io,
                  "close " + tmp_path + ": " + std::strerror(errno));
  }

  if (::rename(tmp_path.c_str(), path.c_str()) < 0) {
    int e = errno;
    ::unlink(tmp_path.c_str());
    throw Problem(ErrorCode::Io, "rename " + tmp_path + " -> " + path.string() +
                                     ": " + std::strerror(e));
  }

  sync_dir_best_effort(parent);
}

std::optional<std::string> read_regular_file_bounded(const fs::path &path,
                                                     size_t max_bytes) {
  Fd fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
  if (fd.fd < 0) {
    if (errno == ENOENT)
      return std::nullopt;
    throw Problem(ErrorCode::Io,
                  "open " + path.string() + ": " + std::strerror(errno));
  }
  struct stat st {};
  if (::fstat(fd.fd, &st) < 0)
    throw Problem(ErrorCode::Io,
                  "fstat " + path.string() + ": " + std::strerror(errno));
  if (!S_ISREG(st.st_mode))
    throw Problem(ErrorCode::Invalid,
                  "expected regular file at " + path.string());
  if (st.st_size < 0 || static_cast<size_t>(st.st_size) > max_bytes)
    throw Problem(ErrorCode::Limit, "file exceeds size limit: " + path.string());

  std::string out;
  out.reserve(static_cast<size_t>(st.st_size));
  char buf[8192];
  for (;;) {
    ssize_t n = ::read(fd.fd, buf, sizeof(buf));
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0)
      throw Problem(ErrorCode::Io,
                    "read " + path.string() + ": " + std::strerror(errno));
    if (n == 0)
      break;
    if (out.size() + static_cast<size_t>(n) > max_bytes)
      throw Problem(ErrorCode::Limit,
                    "file grew beyond size limit: " + path.string());
    out.append(buf, static_cast<size_t>(n));
  }
  return out;
}

class DuplicateKeyCheckerSax : public Json::json_sax_t {
public:
  std::string error;

  bool null() override { return true; }
  bool boolean(bool) override { return true; }
  bool number_integer(number_integer_t) override { return true; }
  bool number_unsigned(number_unsigned_t) override { return true; }
  bool number_float(number_float_t, const string_t &) override { return true; }
  bool string(string_t &) override { return true; }
  bool binary(binary_t &) override { return true; }

  bool start_object(std::size_t) override {
    if (stack_.size() >= kMaxJsonDepth) {
      error = "JSON nesting depth exceeded";
      return false;
    }
    stack_.push_back(Frame{true, {}});
    return true;
  }

  bool key(string_t &val) override {
    if (stack_.empty() || !stack_.back().is_object) {
      error = "unexpected JSON key outside object";
      return false;
    }
    auto [it, inserted] = stack_.back().keys.insert(val);
    if (!inserted) {
      error = "duplicate JSON key: " + val;
      return false;
    }
    return true;
  }

  bool end_object() override {
    if (stack_.empty() || !stack_.back().is_object) {
      error = "mismatched JSON object end";
      return false;
    }
    stack_.pop_back();
    return true;
  }

  bool start_array(std::size_t) override {
    if (stack_.size() >= kMaxJsonDepth) {
      error = "JSON nesting depth exceeded";
      return false;
    }
    stack_.push_back(Frame{false, {}});
    return true;
  }

  bool end_array() override {
    if (stack_.empty() || stack_.back().is_object) {
      error = "mismatched JSON array end";
      return false;
    }
    stack_.pop_back();
    return true;
  }

  bool parse_error(std::size_t, const std::string &,
                   const nlohmann::detail::exception &ex) override {
    if (error.empty())
      error = ex.what();
    return false;
  }

private:
  struct Frame {
    bool is_object{false};
    std::set<std::string> keys;
  };
  std::vector<Frame> stack_;
};

std::optional<Json> parse_json_strict_no_dups(std::string_view raw,
                                              std::string *error_out) {
  if (!validate_json_no_duplicate_keys(raw, error_out))
    return std::nullopt;
  try {
    return Json::parse(raw);
  } catch (const std::exception &e) {
    if (error_out)
      *error_out = e.what();
    return std::nullopt;
  }
}

bool require_string_field(const Json &obj, const char *name, std::string &out,
                          std::string *err) {
  auto it = obj.find(name);
  if (it == obj.end() || !it->is_string()) {
    if (err)
      *err = std::string("missing or non-string field: ") + name;
    return false;
  }
  out = it->get<std::string>();
  return true;
}

bool require_u64_field(const Json &obj, const char *name, uint64_t &out,
                       std::string *err) {
  auto it = obj.find(name);
  if (it == obj.end() || !it->is_number_unsigned()) {
    if (err)
      *err = std::string("missing or non-unsigned-integer field: ") + name;
    return false;
  }
  out = it->get<uint64_t>();
  return true;
}

bool require_u32_field(const Json &obj, const char *name, uint32_t &out,
                       std::string *err) {
  uint64_t v = 0;
  if (!require_u64_field(obj, name, v, err))
    return false;
  if (v > UINT32_MAX) {
    if (err)
      *err = std::string("uint32 field out of range: ") + name;
    return false;
  }
  out = static_cast<uint32_t>(v);
  return true;
}

bool validate_manifest_fields(const ReleaseManifest &m, bool require_sig,
                              std::string *err) {
  auto fail = [&](std::string msg) {
    if (err)
      *err = std::move(msg);
    return false;
  };
  if (m.schema_version != kReleaseManifestSchemaVersion)
    return fail("unsupported manifest schema_version");
  if (m.product != kReleaseProduct)
    return fail("manifest product must be 'side2d'");
  if (!is_valid_channel(m.channel))
    return fail("manifest channel must be 'stable' or 'canary'");
  if (m.release_seq == 0)
    return fail("manifest release_seq must be >= 1");
  if (!is_valid_identifier(m.version, 128))
    return fail("invalid manifest version");
  if (!is_valid_identifier(m.git_sha, 64))
    return fail("invalid manifest git_sha");
  if (m.target_os != "linux")
    return fail("manifest target_os must be 'linux'");
  if (!is_valid_target_arch(m.target_arch))
    return fail("manifest target_arch must be 'x86_64' or 'aarch64'");
  if (!is_valid_identifier(m.abi_floor, 64))
    return fail("invalid manifest abi_floor");
  if (m.size == 0 || m.size > kMaxReleaseBinaryBytes)
    return fail("manifest binary size out of allowed bounds (1..128 MiB)");
  if (!is_lower_hex_string(m.sha256, 64))
    return fail("manifest sha256 must be 64 lowercase hex characters");
  if (m.min_state_schema == 0 || m.max_state_schema < m.min_state_schema)
    return fail("invalid manifest state schema bounds");
  if (m.min_holder_rev == 0)
    return fail("manifest min_holder_rev must be >= 1");
  if (m.issued_at_ms == 0 || m.expires_at_ms <= m.issued_at_ms)
    return fail("invalid manifest issued_at_ms / expires_at_ms");
  if (!is_valid_key_id(m.key_id))
    return fail("invalid manifest key_id");
  if (require_sig && !is_lower_hex_string(m.ed25519_sig, 128))
    return fail("manifest ed25519_sig must be 128 lowercase hex characters");
  return true;
}

FileDigestInfo hash_fd_streaming(int fd, const std::string &label,
                                 uint64_t max_bytes) {
  struct stat st {};
  if (::fstat(fd, &st) < 0)
    throw Problem(ErrorCode::Io, "fstat " + label + ": " + std::strerror(errno));
  if (!S_ISREG(st.st_mode))
    throw Problem(ErrorCode::Invalid, "expected regular file: " + label);
  if (st.st_size <= 0)
    throw Problem(ErrorCode::Invalid, "release binary is empty: " + label);
  if (static_cast<uint64_t>(st.st_size) > max_bytes)
    throw Problem(ErrorCode::Limit,
                  "release binary exceeds size limit: " + label);

  if (::lseek(fd, 0, SEEK_SET) < 0)
    throw Problem(ErrorCode::Io, "lseek " + label + ": " + std::strerror(errno));

  ERR_clear_error();
  EvpMdCtxPtr ctx(EVP_MD_CTX_new());
  if (!ctx || EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) != 1)
    throw Problem(ErrorCode::Io,
                  "EVP_DigestInit_ex failed: " + drain_openssl_errors());

  uint8_t buf[65536];
  uint64_t total = 0;
  for (;;) {
    ssize_t n = ::read(fd, buf, sizeof(buf));
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0)
      throw Problem(ErrorCode::Io,
                    "read " + label + ": " + std::strerror(errno));
    if (n == 0)
      break;
    total += static_cast<uint64_t>(n);
    if (total > max_bytes)
      throw Problem(ErrorCode::Limit,
                    "release binary grew past size limit: " + label);
    if (EVP_DigestUpdate(ctx.get(), buf, static_cast<size_t>(n)) != 1)
      throw Problem(ErrorCode::Io,
                    "EVP_DigestUpdate failed: " + drain_openssl_errors());
  }
  if (total == 0)
    throw Problem(ErrorCode::Invalid, "release binary is empty: " + label);

  std::array<uint8_t, 32> digest{};
  unsigned int dlen = 0;
  if (EVP_DigestFinal_ex(ctx.get(), digest.data(), &dlen) != 1 ||
      dlen != digest.size())
    throw Problem(ErrorCode::Io,
                  "EVP_DigestFinal_ex failed: " + drain_openssl_errors());

  return FileDigestInfo{total, crypto::hex_encode(digest)};
}

FileDigestInfo copy_and_hash_streaming(int src_fd, int dst_fd,
                                       const std::string &src_label,
                                       const std::string &dst_label,
                                       uint64_t max_bytes) {
  if (::lseek(src_fd, 0, SEEK_SET) < 0)
    throw Problem(ErrorCode::Io,
                  "lseek " + src_label + ": " + std::strerror(errno));

  ERR_clear_error();
  EvpMdCtxPtr ctx(EVP_MD_CTX_new());
  if (!ctx || EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) != 1)
    throw Problem(ErrorCode::Io,
                  "EVP_DigestInit_ex failed: " + drain_openssl_errors());

  uint8_t buf[65536];
  uint64_t total = 0;
  for (;;) {
    ssize_t n = ::read(src_fd, buf, sizeof(buf));
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0)
      throw Problem(ErrorCode::Io,
                    "read " + src_label + ": " + std::strerror(errno));
    if (n == 0)
      break;
    total += static_cast<uint64_t>(n);
    if (total > max_bytes)
      throw Problem(ErrorCode::Limit,
                    "release binary grew past size limit: " + src_label);
    if (EVP_DigestUpdate(ctx.get(), buf, static_cast<size_t>(n)) != 1)
      throw Problem(ErrorCode::Io,
                    "EVP_DigestUpdate failed: " + drain_openssl_errors());
    write_all_fd(dst_fd, std::span<const uint8_t>(buf, static_cast<size_t>(n)),
                 "write " + dst_label);
  }
  if (total == 0)
    throw Problem(ErrorCode::Invalid, "release binary is empty: " + src_label);

  std::array<uint8_t, 32> digest{};
  unsigned int dlen = 0;
  if (EVP_DigestFinal_ex(ctx.get(), digest.data(), &dlen) != 1 ||
      dlen != digest.size())
    throw Problem(ErrorCode::Io,
                  "EVP_DigestFinal_ex failed: " + drain_openssl_errors());
  return FileDigestInfo{total, crypto::hex_encode(digest)};
}

uint64_t stat_mtime_ns(const struct stat &st) {
  if (st.st_mtim.tv_sec < 0)
    return 0;
  return static_cast<uint64_t>(st.st_mtim.tv_sec) * 1'000'000'000ULL +
         static_cast<uint64_t>(st.st_mtim.tv_nsec);
}

uint64_t stat_mtime_ms(const struct stat &st) {
  if (st.st_mtim.tv_sec < 0)
    return 0;
  return static_cast<uint64_t>(st.st_mtim.tv_sec) * 1000ULL +
         static_cast<uint64_t>(st.st_mtim.tv_nsec) / 1'000'000ULL;
}

} // namespace

// ---------------------------------------------------------------------------
// Runtime metadata & helpers
// ---------------------------------------------------------------------------

std::string current_release_version() {
#ifdef SIDE2_BUILD_VERSION
  return SIDE2_BUILD_VERSION;
#else
  return "0.4.0-dev";
#endif
}

std::string current_release_git_sha() {
#ifdef SIDE2_GIT_SHA
  return SIDE2_GIT_SHA;
#else
  return "dev";
#endif
}

std::string current_target_os() {
#if defined(__linux__)
  return "linux";
#else
  return "unknown";
#endif
}

std::string current_target_arch() {
#if defined(__x86_64__) || defined(_M_X64)
  return "x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64)
  return "aarch64";
#else
  return "unknown";
#endif
}

std::string current_abi_floor() {
#ifdef SIDE2_ABI_FLOOR
  return SIDE2_ABI_FLOOR;
#elif defined(__GLIBC__) && defined(__GLIBC_MINOR__)
  return "glibc-" + std::to_string(__GLIBC__) + "." +
         std::to_string(__GLIBC_MINOR__);
#else
  return "glibc-2.38";
#endif
}

uint32_t current_state_schema_version() { return 1; }

uint32_t current_holder_protocol_rev() {
  return static_cast<uint32_t>(protocol_version);
}

HostReleaseCaps HostReleaseCaps::local_default() {
  HostReleaseCaps caps;
  caps.target_os = current_target_os();
  caps.target_arch = current_target_arch();
  caps.state_schema = current_state_schema_version();
  caps.oldest_holder_rev = current_holder_protocol_rev();
  caps.abi_floor = current_abi_floor();
  return caps;
}

FileDigestInfo hash_file_streaming(const std::string &path,
                                   uint64_t max_bytes) {
  Fd fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC));
  if (fd.fd < 0)
    throw Problem(ErrorCode::Io, "open " + path + ": " + std::strerror(errno));
  return hash_fd_streaming(fd.fd, path, max_bytes);
}

bool validate_json_no_duplicate_keys(std::string_view raw,
                                     std::string *error_out) {
  DuplicateKeyCheckerSax sax;
  bool ok = Json::sax_parse(raw, &sax, Json::input_format_t::json,
                            /*strict=*/true);
  if (!ok) {
    if (error_out)
      *error_out = sax.error.empty() ? "invalid JSON" : sax.error;
    return false;
  }
  return true;
}

// ---------------------------------------------------------------------------
// Operator Release Keypair & Trusted Release Key Store
// ---------------------------------------------------------------------------

GeneratedReleaseKeypair generate_release_keypair(
    const std::string &priv_key_path, const std::string &pub_key_path,
    const std::string &key_id) {
  if (!is_valid_key_id(key_id))
    throw Problem(ErrorCode::Invalid, "invalid release key_id");
  if (priv_key_path.empty() || pub_key_path.empty())
    throw Problem(ErrorCode::Invalid, "key paths must not be empty");
  if (priv_key_path == pub_key_path)
    throw Problem(ErrorCode::Invalid,
                  "private and public key paths must differ");

  ERR_clear_error();
  EvpPkeyCtxPtr kctx(EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, nullptr));
  if (!kctx || EVP_PKEY_keygen_init(kctx.get()) <= 0)
    throw Problem(ErrorCode::Io,
                  "EVP_PKEY_keygen_init(ED25519) failed: " +
                      drain_openssl_errors());
  EVP_PKEY *raw_pkey = nullptr;
  if (EVP_PKEY_keygen(kctx.get(), &raw_pkey) <= 0 || !raw_pkey)
    throw Problem(ErrorCode::Io,
                  "EVP_PKEY_keygen(ED25519) failed: " + drain_openssl_errors());
  EvpPkeyPtr pkey(raw_pkey);

  BioPtr priv_bio(BIO_new(BIO_s_mem()));
  if (!priv_bio ||
      PEM_write_bio_PrivateKey(priv_bio.get(), pkey.get(), nullptr, nullptr, 0,
                               nullptr, nullptr) != 1)
    throw Problem(ErrorCode::Io,
                  "failed to encode Ed25519 private key PEM: " +
                      drain_openssl_errors());
  std::string priv_pem = bio_to_string(priv_bio.get());

  BioPtr pub_bio(BIO_new(BIO_s_mem()));
  if (!pub_bio || PEM_write_bio_PUBKEY(pub_bio.get(), pkey.get()) != 1)
    throw Problem(ErrorCode::Io,
                  "failed to encode Ed25519 public key PEM: " +
                      drain_openssl_errors());
  std::string pub_pem = bio_to_string(pub_bio.get());

  std::string fp = spki_fingerprint_from_pubkey_pem(pub_pem);

  write_file_atomic(fs::path(priv_key_path), priv_pem, 0600);
  std::string pub_entry =
      TrustedReleaseKeys::format_public_key_entry(key_id, pub_pem);
  write_file_atomic(fs::path(pub_key_path), pub_entry, 0644);

  GeneratedReleaseKeypair res;
  res.key_id = key_id;
  res.private_key_pem = std::move(priv_pem);
  res.public_key_pem = std::move(pub_pem);
  res.fingerprint_hex = std::move(fp);
  res.private_key_path = priv_key_path;
  res.public_key_path = pub_key_path;
  return res;
}

std::string
TrustedReleaseKeys::format_public_key_entry(std::string_view key_id,
                                            std::string_view pubkey_pem) {
  if (!is_valid_key_id(key_id))
    throw Problem(ErrorCode::Invalid, "invalid release key_id");
  (void)spki_fingerprint_from_pubkey_pem(pubkey_pem);

  std::string out = "# key_id: " + std::string(key_id) + "\n";
  out.append(pubkey_pem);
  if (!out.empty() && out.back() != '\n')
    out.push_back('\n');
  return out;
}

TrustedReleaseKeys TrustedReleaseKeys::parse(std::string_view text) {
  TrustedReleaseKeys store;
  std::istringstream in{std::string(text)};
  std::string line;
  std::string pending_key_id;
  bool in_pem = false;
  std::string pem_buf;

  auto extract_key_id_line = [](const std::string &trimmed,
                                std::string &out_id) -> bool {
    std::string_view sv = trimmed;
    if (sv.starts_with("#")) {
      sv.remove_prefix(1);
      while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t'))
        sv.remove_prefix(1);
    }
    if (sv.starts_with("key_id:")) {
      out_id = trim_ascii(sv.substr(7));
      return true;
    }
    if (sv.starts_with("key_id=")) {
      out_id = trim_ascii(sv.substr(7));
      return true;
    }
    return false;
  };

  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    std::string trimmed = trim_ascii(line);

    if (in_pem) {
      pem_buf += line;
      pem_buf.push_back('\n');
      if (trimmed == "-----END PUBLIC KEY-----") {
        if (pending_key_id.empty())
          throw Problem(ErrorCode::Invalid,
                        "public key PEM missing preceding key_id header");
        if (store.contains(pending_key_id))
          throw Problem(ErrorCode::Invalid,
                        "duplicate trusted release key_id: " + pending_key_id);
        store.add_key(pending_key_id, pem_buf);
        pending_key_id.clear();
        pem_buf.clear();
        in_pem = false;
      }
      continue;
    }

    if (trimmed.empty())
      continue;

    std::string maybe_id;
    if (extract_key_id_line(trimmed, maybe_id)) {
      if (!is_valid_key_id(maybe_id))
        throw Problem(ErrorCode::Invalid,
                      "invalid key_id in trusted_release_keys.pub: " +
                          maybe_id);
      pending_key_id = std::move(maybe_id);
      continue;
    }

    if (trimmed.starts_with("#"))
      continue;

    if (trimmed == "-----BEGIN PUBLIC KEY-----") {
      if (pending_key_id.empty())
        throw Problem(ErrorCode::Invalid,
                      "public key PEM missing preceding '# key_id: <id>'");
      in_pem = true;
      pem_buf = line + "\n";
      continue;
    }

    throw Problem(ErrorCode::Invalid,
                  "unexpected line in trusted_release_keys.pub: " + trimmed);
  }

  if (in_pem)
    throw Problem(ErrorCode::Invalid,
                  "unterminated PUBLIC KEY PEM block in trusted keys");
  if (!pending_key_id.empty())
    throw Problem(ErrorCode::Invalid,
                  "dangling key_id without PUBLIC KEY block: " +
                      pending_key_id);

  return store;
}

TrustedReleaseKeys TrustedReleaseKeys::load_file(const std::string &path) {
  auto raw = read_regular_file_bounded(fs::path(path), kMaxKeysFileBytes);
  if (!raw)
    throw Problem(ErrorCode::Missing,
                  "trusted release keys file not found: " + path);
  return parse(*raw);
}

void TrustedReleaseKeys::add_key(const std::string &key_id,
                                 const std::string &pubkey_pem) {
  if (!is_valid_key_id(key_id))
    throw Problem(ErrorCode::Invalid, "invalid release key_id");
  // Validates that pubkey_pem is a valid Ed25519 SPKI public key.
  (void)spki_fingerprint_from_pubkey_pem(pubkey_pem);
  keys_[key_id] = pubkey_pem;
}

bool TrustedReleaseKeys::remove_key(std::string_view key_id) {
  auto it = keys_.find(std::string(key_id));
  if (it == keys_.end())
    return false;
  keys_.erase(it);
  return true;
}

std::optional<std::string>
TrustedReleaseKeys::find_key(std::string_view key_id) const {
  auto it = keys_.find(std::string(key_id));
  if (it == keys_.end())
    return std::nullopt;
  return it->second;
}

bool TrustedReleaseKeys::contains(std::string_view key_id) const {
  return keys_.find(std::string(key_id)) != keys_.end();
}

std::string TrustedReleaseKeys::serialize() const {
  std::string out;
  for (const auto &[id, pem] : keys_) {
    if (!out.empty())
      out.push_back('\n');
    out += format_public_key_entry(id, pem);
  }
  return out;
}

void TrustedReleaseKeys::save_file(const std::string &path) const {
  write_file_atomic(fs::path(path), serialize(), 0644);
}

// ---------------------------------------------------------------------------
// Canonical Signed Release Manifest
// ---------------------------------------------------------------------------

namespace {

Json manifest_unsigned_json_obj(const ReleaseManifest &m) {
  // nlohmann::json uses std::map for object keys -> deterministic sorted order.
  Json j = Json::object();
  j["abi_floor"] = m.abi_floor;
  j["channel"] = m.channel;
  j["expires_at_ms"] = m.expires_at_ms;
  j["git_sha"] = m.git_sha;
  j["issued_at_ms"] = m.issued_at_ms;
  j["key_id"] = m.key_id;
  j["max_state_schema"] = m.max_state_schema;
  j["min_holder_rev"] = m.min_holder_rev;
  j["min_state_schema"] = m.min_state_schema;
  j["product"] = m.product;
  j["release_seq"] = m.release_seq;
  j["schema_version"] = m.schema_version;
  j["sha256"] = m.sha256;
  j["size"] = m.size;
  j["target_arch"] = m.target_arch;
  j["target_os"] = m.target_os;
  j["version"] = m.version;
  return j;
}

} // namespace

std::string canonical_unsigned_manifest_json(const ReleaseManifest &manifest) {
  return manifest_unsigned_json_obj(manifest).dump();
}

std::string canonical_signed_manifest_json(const ReleaseManifest &manifest) {
  Json j = manifest_unsigned_json_obj(manifest);
  j["ed25519_sig"] = manifest.ed25519_sig;
  return j.dump();
}

std::optional<ReleaseManifest>
parse_release_manifest(std::string_view manifest_json, std::string *error_out) {
  if (manifest_json.empty() || manifest_json.size() > kMaxManifestBytes) {
    if (error_out)
      *error_out = "manifest JSON empty or exceeds 64 KiB limit";
    return std::nullopt;
  }

  auto parsed = parse_json_strict_no_dups(manifest_json, error_out);
  if (!parsed)
    return std::nullopt;
  if (!parsed->is_object()) {
    if (error_out)
      *error_out = "manifest JSON root must be an object";
    return std::nullopt;
  }

  static const std::set<std::string> kAllowedKeys = {
      "schema_version",   "product",          "channel",
      "release_seq",      "version",          "git_sha",
      "target_os",        "target_arch",      "abi_floor",
      "size",             "sha256",           "min_state_schema",
      "max_state_schema", "min_holder_rev",   "issued_at_ms",
      "expires_at_ms",    "key_id",           "ed25519_sig",
  };
  for (auto it = parsed->begin(); it != parsed->end(); ++it) {
    if (!kAllowedKeys.contains(it.key())) {
      if (error_out)
        *error_out = "unexpected field in manifest JSON: " + it.key();
      return std::nullopt;
    }
  }

  ReleaseManifest m;
  if (!require_u32_field(*parsed, "schema_version", m.schema_version,
                         error_out) ||
      !require_string_field(*parsed, "product", m.product, error_out) ||
      !require_string_field(*parsed, "channel", m.channel, error_out) ||
      !require_u64_field(*parsed, "release_seq", m.release_seq, error_out) ||
      !require_string_field(*parsed, "version", m.version, error_out) ||
      !require_string_field(*parsed, "git_sha", m.git_sha, error_out) ||
      !require_string_field(*parsed, "target_os", m.target_os, error_out) ||
      !require_string_field(*parsed, "target_arch", m.target_arch, error_out) ||
      !require_string_field(*parsed, "abi_floor", m.abi_floor, error_out) ||
      !require_u64_field(*parsed, "size", m.size, error_out) ||
      !require_string_field(*parsed, "sha256", m.sha256, error_out) ||
      !require_u32_field(*parsed, "min_state_schema", m.min_state_schema,
                         error_out) ||
      !require_u32_field(*parsed, "max_state_schema", m.max_state_schema,
                         error_out) ||
      !require_u32_field(*parsed, "min_holder_rev", m.min_holder_rev,
                         error_out) ||
      !require_u64_field(*parsed, "issued_at_ms", m.issued_at_ms, error_out) ||
      !require_u64_field(*parsed, "expires_at_ms", m.expires_at_ms,
                         error_out) ||
      !require_string_field(*parsed, "key_id", m.key_id, error_out) ||
      !require_string_field(*parsed, "ed25519_sig", m.ed25519_sig, error_out)) {
    return std::nullopt;
  }

  if (!validate_manifest_fields(m, /*require_sig=*/true, error_out))
    return std::nullopt;

  return m;
}

SignedRelease sign_release_binary(const std::string &binary_path,
                                  std::string_view priv_key_pem,
                                  const std::string &key_id,
                                  const ReleaseSignParams &params) {
  auto digest = hash_file_streaming(binary_path, kMaxReleaseBinaryBytes);

  ReleaseManifest m;
  m.schema_version = kReleaseManifestSchemaVersion;
  m.product = std::string(kReleaseProduct);
  m.channel = params.channel;
  m.release_seq = params.release_seq;
  m.version = params.version;
  m.git_sha = params.git_sha;
  m.target_os = params.target_os.empty() ? current_target_os() : params.target_os;
  m.target_arch =
      params.target_arch.empty() ? current_target_arch() : params.target_arch;
  m.abi_floor = params.abi_floor;
  m.size = digest.size;
  m.sha256 = digest.sha256_hex;
  m.min_state_schema = params.min_state_schema;
  m.max_state_schema = params.max_state_schema;
  m.min_holder_rev = params.min_holder_rev;
  m.issued_at_ms = params.issued_at_ms;
  m.expires_at_ms = params.expires_at_ms;
  m.key_id = key_id;

  std::string err;
  if (!validate_manifest_fields(m, /*require_sig=*/false, &err))
    throw Problem(ErrorCode::Invalid, "invalid release sign params: " + err);

  std::string unsigned_canonical = canonical_unsigned_manifest_json(m);

  HostIdentity signer;
  signer.private_key_pem = std::string(priv_key_pem);
  auto sig_bytes =
      signer.ed25519_sign(kReleaseManifestDomain, unsigned_canonical);
  m.ed25519_sig = crypto::hex_encode(sig_bytes);

  std::string signed_canonical = canonical_signed_manifest_json(m);
  return SignedRelease{std::move(m), std::move(signed_canonical)};
}

ManifestVerifyResult verify_manifest_stateless(
    std::string_view manifest_json, const TrustedReleaseKeys &trusted_keys,
    const HostReleaseCaps &host_caps, uint64_t now_ms) {
  ManifestVerifyResult res;
  std::string err;
  auto parsed = parse_release_manifest(manifest_json, &err);
  if (!parsed) {
    res.error = std::move(err);
    return res;
  }
  const ReleaseManifest &m = *parsed;

  if (m.target_os != host_caps.target_os) {
    res.error = "manifest target_os mismatch: manifest=" + m.target_os +
                " host=" + host_caps.target_os;
    return res;
  }
  if (m.target_arch != host_caps.target_arch) {
    res.error = "manifest target_arch mismatch: manifest=" + m.target_arch +
                " host=" + host_caps.target_arch;
    return res;
  }
  if (host_caps.state_schema < m.min_state_schema ||
      host_caps.state_schema > m.max_state_schema) {
    res.error = "manifest incompatible with host state_schema=" +
                std::to_string(host_caps.state_schema) + " (supported " +
                std::to_string(m.min_state_schema) + ".." +
                std::to_string(m.max_state_schema) + ")";
    return res;
  }
  if (m.min_holder_rev > host_caps.oldest_holder_rev) {
    res.error = "manifest requires min_holder_rev=" +
                std::to_string(m.min_holder_rev) +
                " > host oldest_holder_rev=" +
                std::to_string(host_caps.oldest_holder_rev);
    return res;
  }
  if (now_ms >= m.expires_at_ms) {
    res.error = "manifest expired";
    return res;
  }
  if (m.issued_at_ms > now_ms &&
      (m.issued_at_ms - now_ms) > kReleaseMaxClockSkewMs) {
    res.error = "manifest issued_at_ms is too far in the future";
    return res;
  }

  auto pub_pem = trusted_keys.find_key(m.key_id);
  if (!pub_pem) {
    res.error = "unknown or untrusted release key_id: " + m.key_id;
    return res;
  }
  auto sig_bytes = crypto::hex_decode(m.ed25519_sig);
  if (!sig_bytes || sig_bytes->size() != 64) {
    res.error = "malformed ed25519_sig hex";
    return res;
  }
  std::string unsigned_canonical = canonical_unsigned_manifest_json(m);
  if (!HostIdentity::ed25519_verify(*pub_pem, kReleaseManifestDomain,
                                    unsigned_canonical, *sig_bytes)) {
    res.error = "Ed25519 signature verification failed";
    return res;
  }

  res.ok = true;
  res.manifest = std::move(*parsed);
  return res;
}

// ---------------------------------------------------------------------------
// Persistent Trust & Quarantine Store (<state_dir>/update_trust.json)
// ---------------------------------------------------------------------------

struct ReleaseTrustStore::Impl {
  std::string state_dir;
  mutable std::mutex mu;
  std::map<std::string, uint64_t> highest_seq;
  std::map<std::string, QuarantineRecord> quarantined;
  std::vector<TrustHistoryEvent> history;

  fs::path file_path() const {
    return fs::path(state_dir) / "update_trust.json";
  }

  Json to_json_locked() const {
    Json root = Json::object();
    root["schema_version"] = kReleaseTrustSchemaVersion;

    Json jseq = Json::object();
    for (const auto &[ch, seq] : highest_seq)
      jseq[ch] = seq;
    root["highest_accepted_seq"] = std::move(jseq);

    Json jq = Json::object();
    for (const auto &[sha, rec] : quarantined) {
      jq[sha] = Json{
          {"reason", rec.reason},
          {"quarantined_at_ms", rec.quarantined_at_ms},
      };
    }
    root["quarantined"] = std::move(jq);

    Json jh = Json::array();
    for (const auto &ev : history) {
      jh.push_back(Json{
          {"ts_ms", ev.ts_ms},
          {"action", ev.action},
          {"sha256", ev.sha256},
          {"release_seq", ev.release_seq},
          {"version", ev.version},
          {"detail", ev.detail},
      });
    }
    root["history"] = std::move(jh);
    return root;
  }

  void append_history_locked(TrustHistoryEvent ev) {
    history.push_back(std::move(ev));
    if (history.size() > kReleaseTrustHistoryLimit) {
      size_t excess = history.size() - kReleaseTrustHistoryLimit;
      history.erase(history.begin(),
                    history.begin() + static_cast<ptrdiff_t>(excess));
    }
  }

  void save_locked() const {
    private_directory(state_dir);
    std::string serialized = to_json_locked().dump(2) + "\n";
    write_file_atomic(file_path(), serialized, 0600);
  }
};

ReleaseTrustStore::ReleaseTrustStore(std::string state_dir)
    : impl_(std::make_unique<Impl>()) {
  impl_->state_dir = strip_trailing_slashes(std::move(state_dir));
  if (impl_->state_dir.empty())
    throw Problem(ErrorCode::Invalid, "state_dir must not be empty");
}

ReleaseTrustStore::~ReleaseTrustStore() = default;
ReleaseTrustStore::ReleaseTrustStore(ReleaseTrustStore &&) noexcept = default;
ReleaseTrustStore &
ReleaseTrustStore::operator=(ReleaseTrustStore &&) noexcept = default;

ReleaseTrustStore ReleaseTrustStore::open(const std::string &state_dir) {
  ReleaseTrustStore store(state_dir);
  store.load();
  return store;
}

std::string ReleaseTrustStore::path() const {
  return impl_->file_path().string();
}

void ReleaseTrustStore::load() {
  std::lock_guard<std::mutex> lock(impl_->mu);
  impl_->highest_seq.clear();
  impl_->quarantined.clear();
  impl_->history.clear();

  auto raw = read_regular_file_bounded(impl_->file_path(), kMaxTrustFileBytes);
  if (!raw)
    return;

  std::string err;
  auto parsed = parse_json_strict_no_dups(*raw, &err);
  if (!parsed || !parsed->is_object())
    throw Problem(ErrorCode::Invalid,
                  "corrupt update_trust.json: " +
                      (err.empty() ? "root must be object" : err));

  if (parsed->contains("schema_version")) {
    uint32_t schema = 0;
    if (!require_u32_field(*parsed, "schema_version", schema, &err) ||
        schema != kReleaseTrustSchemaVersion)
      throw Problem(ErrorCode::Version,
                    "unsupported update_trust.json schema_version");
  }

  if (parsed->contains("highest_accepted_seq")) {
    const auto &jseq = (*parsed)["highest_accepted_seq"];
    if (!jseq.is_object())
      throw Problem(ErrorCode::Invalid,
                    "update_trust.json highest_accepted_seq must be object");
    for (auto it = jseq.begin(); it != jseq.end(); ++it) {
      if (!it->is_number_unsigned())
        throw Problem(ErrorCode::Invalid,
                      "update_trust.json seq must be unsigned integer");
      impl_->highest_seq[it.key()] = it->get<uint64_t>();
    }
  }

  if (parsed->contains("quarantined")) {
    const auto &jq = (*parsed)["quarantined"];
    if (!jq.is_object())
      throw Problem(ErrorCode::Invalid,
                    "update_trust.json quarantined must be object");
    for (auto it = jq.begin(); it != jq.end(); ++it) {
      if (!is_lower_hex_string(it.key(), 64) || !it->is_object())
        throw Problem(ErrorCode::Invalid,
                      "invalid quarantined entry in update_trust.json");
      QuarantineRecord rec;
      rec.sha256 = it.key();
      if (!require_string_field(*it, "reason", rec.reason, &err) ||
          !require_u64_field(*it, "quarantined_at_ms", rec.quarantined_at_ms,
                             &err))
        throw Problem(ErrorCode::Invalid,
                      "invalid quarantined entry: " + err);
      impl_->quarantined[rec.sha256] = std::move(rec);
    }
  }

  if (parsed->contains("history")) {
    const auto &jh = (*parsed)["history"];
    if (!jh.is_array())
      throw Problem(ErrorCode::Invalid,
                    "update_trust.json history must be array");
    for (const auto &item : jh) {
      if (!item.is_object())
        throw Problem(ErrorCode::Invalid,
                      "update_trust.json history entry must be object");
      TrustHistoryEvent ev;
      if (!require_u64_field(item, "ts_ms", ev.ts_ms, &err) ||
          !require_string_field(item, "action", ev.action, &err) ||
          !require_string_field(item, "sha256", ev.sha256, &err) ||
          !require_u64_field(item, "release_seq", ev.release_seq, &err) ||
          !require_string_field(item, "version", ev.version, &err) ||
          !require_string_field(item, "detail", ev.detail, &err))
        throw Problem(ErrorCode::Invalid,
                      "invalid history entry in update_trust.json: " + err);
      impl_->history.push_back(std::move(ev));
    }
    if (impl_->history.size() > kReleaseTrustHistoryLimit) {
      size_t excess = impl_->history.size() - kReleaseTrustHistoryLimit;
      impl_->history.erase(impl_->history.begin(),
                           impl_->history.begin() +
                               static_cast<ptrdiff_t>(excess));
    }
  }
}

void ReleaseTrustStore::save() const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  impl_->save_locked();
}

ManifestVerifyResult
ReleaseTrustStore::verify_manifest(std::string_view manifest_json,
                                   const TrustedReleaseKeys &trusted_keys,
                                   const HostReleaseCaps &host_caps,
                                   uint64_t now_ms, bool allow_same_seq) const {
  auto res =
      verify_manifest_stateless(manifest_json, trusted_keys, host_caps, now_ms);
  if (!res.ok)
    return res;

  const ReleaseManifest &m = *res.manifest;
  std::lock_guard<std::mutex> lock(impl_->mu);

  if (auto qit = impl_->quarantined.find(m.sha256);
      qit != impl_->quarantined.end()) {
    res.ok = false;
    res.manifest.reset();
    res.error = "release sha256 is quarantined: " + qit->second.reason;
    return res;
  }

  uint64_t hi = 0;
  if (auto sit = impl_->highest_seq.find(m.channel);
      sit != impl_->highest_seq.end())
    hi = sit->second;

  bool seq_ok = allow_same_seq ? (m.release_seq >= hi) : (m.release_seq > hi);
  if (!seq_ok) {
    res.ok = false;
    res.manifest.reset();
    res.error = "manifest release_seq downgrade rejected: got " +
                std::to_string(m.release_seq) + ", highest accepted for " +
                m.channel + " is " + std::to_string(hi);
    return res;
  }

  return res;
}

void ReleaseTrustStore::record_accepted(const ReleaseManifest &manifest,
                                        uint64_t now_ms,
                                        const std::string &detail) {
  std::string err;
  if (!validate_manifest_fields(manifest, /*require_sig=*/true, &err))
    throw Problem(ErrorCode::Invalid,
                  "cannot record invalid manifest: " + err);

  std::lock_guard<std::mutex> lock(impl_->mu);
  uint64_t &cur = impl_->highest_seq[manifest.channel];
  if (manifest.release_seq > cur)
    cur = manifest.release_seq;
  impl_->append_history_locked(TrustHistoryEvent{
      now_ms,
      "accepted",
      manifest.sha256,
      manifest.release_seq,
      manifest.version,
      detail,
  });
  impl_->save_locked();
}

void ReleaseTrustStore::quarantine_sha256(const std::string &sha256,
                                          const std::string &reason,
                                          uint64_t now_ms, uint64_t release_seq,
                                          const std::string &version) {
  if (!is_lower_hex_string(sha256, 64))
    throw Problem(ErrorCode::Invalid,
                  "quarantine sha256 must be 64 lowercase hex chars");
  if (!valid_utf8(reason) || reason.size() > 1024)
    throw Problem(ErrorCode::Invalid, "invalid quarantine reason");

  std::lock_guard<std::mutex> lock(impl_->mu);
  impl_->quarantined[sha256] = QuarantineRecord{sha256, reason, now_ms};
  impl_->append_history_locked(TrustHistoryEvent{
      now_ms,
      "quarantined",
      sha256,
      release_seq,
      version,
      reason,
  });
  impl_->save_locked();
}

bool ReleaseTrustStore::is_quarantined(std::string_view sha256) const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->quarantined.find(std::string(sha256)) !=
         impl_->quarantined.end();
}

std::optional<QuarantineRecord>
ReleaseTrustStore::quarantine_info(std::string_view sha256) const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  auto it = impl_->quarantined.find(std::string(sha256));
  if (it == impl_->quarantined.end())
    return std::nullopt;
  return it->second;
}

uint64_t
ReleaseTrustStore::highest_accepted_seq(std::string_view channel) const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  auto it = impl_->highest_seq.find(std::string(channel));
  return it == impl_->highest_seq.end() ? 0 : it->second;
}

std::vector<TrustHistoryEvent> ReleaseTrustStore::history() const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->history;
}

std::string ReleaseTrustStore::status_json() const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->to_json_locked().dump();
}

// ---------------------------------------------------------------------------
// Bounded Disk-Capped Chunked Release Cache
// ---------------------------------------------------------------------------

struct ReleaseCache::Impl {
  struct DownloadSession {
    uint64_t expected_size{0};
    fs::path part_path;
    // Sorted, merged, non-overlapping [start, end) byte intervals written.
    std::vector<std::pair<uint64_t, uint64_t>> intervals;

    void add_interval(uint64_t start, uint64_t end) {
      if (start >= end)
        return;
      intervals.emplace_back(start, end);
      std::sort(intervals.begin(), intervals.end());
      std::vector<std::pair<uint64_t, uint64_t>> merged;
      merged.reserve(intervals.size());
      for (const auto &iv : intervals) {
        if (merged.empty() || iv.first > merged.back().second) {
          merged.push_back(iv);
        } else {
          merged.back().second = std::max(merged.back().second, iv.second);
        }
      }
      intervals = std::move(merged);
    }

    bool is_complete() const {
      return intervals.size() == 1 && intervals[0].first == 0 &&
             intervals[0].second == expected_size;
    }
  };

  struct CacheEntryMeta {
    CachedRelease entry;
    uint64_t mtime_ns{0};
  };

  std::string state_dir;
  uint64_t max_bytes{kDefaultReleaseCacheMaxBytes};
  mutable std::mutex mu;
  std::string active_sha256;
  std::map<std::string, DownloadSession> downloads;

  fs::path updates_root() const { return fs::path(state_dir) / "updates"; }
  fs::path cache_root() const { return updates_root() / "cache"; }
  fs::path downloads_root() const { return updates_root() / "downloads"; }
  fs::path entry_dir(std::string_view sha) const {
    return cache_root() / std::string(sha);
  }
  fs::path part_file(std::string_view sha) const {
    return downloads_root() / (std::string(sha) + ".part");
  }

  void ensure_dirs_locked() const {
    private_directory(state_dir);
    std::error_code ec;
    fs::create_directories(cache_root(), ec);
    if (ec)
      throw Problem(ErrorCode::Io, "create release cache dir: " + ec.message());
    fs::create_directories(downloads_root(), ec);
    if (ec)
      throw Problem(ErrorCode::Io,
                    "create release downloads dir: " + ec.message());
  }

  std::optional<CacheEntryMeta>
  inspect_entry_locked(const fs::path &dir_path,
                       const std::string &expected_sha) const {
    if (!is_lower_hex_string(expected_sha, 64))
      return std::nullopt;
    fs::path manifest_path = dir_path / "manifest.json";
    fs::path binary_path = dir_path / "side2d.bin";

    struct stat mst {};
    struct stat bst {};
    if (::lstat(manifest_path.c_str(), &mst) != 0 || !S_ISREG(mst.st_mode))
      return std::nullopt;
    if (::lstat(binary_path.c_str(), &bst) != 0 || !S_ISREG(bst.st_mode))
      return std::nullopt;

    std::optional<std::string> raw;
    try {
      raw = read_regular_file_bounded(manifest_path, kMaxManifestBytes);
    } catch (...) {
      return std::nullopt;
    }
    if (!raw)
      return std::nullopt;

    auto parsed = parse_release_manifest(*raw);
    if (!parsed)
      return std::nullopt;
    if (parsed->sha256 != expected_sha)
      return std::nullopt;
    if (bst.st_size < 0 || static_cast<uint64_t>(bst.st_size) != parsed->size)
      return std::nullopt;

    CacheEntryMeta meta;
    meta.entry.manifest = std::move(*parsed);
    meta.entry.binary_path = binary_path.string();
    meta.entry.manifest_path = manifest_path.string();
    meta.entry.total_bytes =
        static_cast<uint64_t>(bst.st_size) + static_cast<uint64_t>(mst.st_size);
    meta.entry.mtime_ms = stat_mtime_ms(mst);
    meta.mtime_ns = stat_mtime_ns(mst);
    return meta;
  }

  bool available_locked(std::string_view sha) const {
    struct stat st{};
    return ::lstat((entry_dir(sha) / ".pending").c_str(), &st) < 0 &&
           errno == ENOENT;
  }

  std::vector<CacheEntryMeta> scan_entries_locked() const {
    std::vector<CacheEntryMeta> out;
    std::error_code ec;
    if (!fs::exists(cache_root(), ec) || !fs::is_directory(cache_root(), ec))
      return out;
    for (const auto &it : fs::directory_iterator(cache_root(), ec)) {
      if (ec)
        break;
      if (!it.is_directory())
        continue;
      std::string name = it.path().filename().string();
      if (!is_lower_hex_string(name, 64))
        continue;
      if (auto meta = inspect_entry_locked(it.path(), name))
        out.push_back(std::move(*meta));
    }
    return out;
  }

  void evict_for_space_locked(uint64_t incoming_bytes,
                              std::string_view protected_sha) const {
    if (incoming_bytes > max_bytes)
      throw Problem(ErrorCode::Limit,
                    "release size exceeds release cache disk cap");

    auto entries = scan_entries_locked();
    uint64_t total = 0;
    uint64_t existing_protected_bytes = 0;
    for (const auto &e : entries) {
      total += e.entry.total_bytes;
      if (e.entry.manifest.sha256 == protected_sha)
        existing_protected_bytes = e.entry.total_bytes;
    }

    // Account for replacing an existing entry with the same sha256.
    uint64_t effective_total =
        total >= existing_protected_bytes ? (total - existing_protected_bytes)
                                          : 0;
    if (effective_total + incoming_bytes <= max_bytes)
      return;

    // Evict oldest non-active entries first (mtime_ns asc, release_seq asc).
    std::vector<CacheEntryMeta> evictable;
    for (const auto &e : entries) {
      if (e.entry.manifest.sha256 == protected_sha)
        continue;
      if (!active_sha256.empty() && e.entry.manifest.sha256 == active_sha256)
        continue;
      evictable.push_back(e);
    }
    std::sort(evictable.begin(), evictable.end(),
              [](const CacheEntryMeta &a, const CacheEntryMeta &b) {
                if (a.mtime_ns != b.mtime_ns)
                  return a.mtime_ns < b.mtime_ns;
                if (a.entry.manifest.release_seq !=
                    b.entry.manifest.release_seq)
                  return a.entry.manifest.release_seq <
                         b.entry.manifest.release_seq;
                return a.entry.manifest.sha256 < b.entry.manifest.sha256;
              });

    for (const auto &victim : evictable) {
      if (effective_total + incoming_bytes <= max_bytes)
        break;
      std::error_code ec;
      fs::remove_all(entry_dir(victim.entry.manifest.sha256), ec);
      if (!ec) {
        effective_total = effective_total >= victim.entry.total_bytes
                              ? (effective_total - victim.entry.total_bytes)
                              : 0;
      }
    }

    if (effective_total + incoming_bytes > max_bytes)
      throw Problem(ErrorCode::Limit,
                    "release cache disk cap exceeded (active release pinned)");
  }

  void promote_staged_dir_locked(const fs::path &stage_dir,
                                 const fs::path &final_dir) const {
    sync_dir_best_effort(stage_dir);

    std::error_code ec;
    fs::path backup_dir;
    if (fs::exists(final_dir, ec)) {
      backup_dir = cache_root() / (".old-" + crypto::random_hex(6));
      if (::rename(final_dir.c_str(), backup_dir.c_str()) < 0) {
        int e = errno;
        fs::remove_all(stage_dir, ec);
        throw Problem(ErrorCode::Io, "move aside existing cache entry: " +
                                         std::string(std::strerror(e)));
      }
    }

    if (::rename(stage_dir.c_str(), final_dir.c_str()) < 0) {
      int e = errno;
      if (!backup_dir.empty())
        (void)::rename(backup_dir.c_str(), final_dir.c_str());
      fs::remove_all(stage_dir, ec);
      throw Problem(ErrorCode::Io, "promote staged release into cache: " +
                                       std::string(std::strerror(e)));
    }

    sync_dir_best_effort(cache_root());
    if (!backup_dir.empty())
      fs::remove_all(backup_dir, ec);
  }
};

ReleaseCache::ReleaseCache(std::string state_dir, uint64_t max_bytes)
    : impl_(std::make_unique<Impl>()) {
  impl_->state_dir = strip_trailing_slashes(std::move(state_dir));
  if (impl_->state_dir.empty())
    throw Problem(ErrorCode::Invalid, "state_dir must not be empty");
  if (max_bytes == 0)
    throw Problem(ErrorCode::Invalid, "release cache max_bytes must be > 0");
  impl_->max_bytes = max_bytes;
}

ReleaseCache::~ReleaseCache() = default;
ReleaseCache::ReleaseCache(ReleaseCache &&) noexcept = default;
ReleaseCache &ReleaseCache::operator=(ReleaseCache &&) noexcept = default;

std::string ReleaseCache::cache_dir() const {
  return impl_->cache_root().string();
}

uint64_t ReleaseCache::max_bytes() const { return impl_->max_bytes; }

uint64_t ReleaseCache::total_cached_bytes() const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  uint64_t total = 0;
  for (const auto &e : impl_->scan_entries_locked())
    total += e.entry.total_bytes;
  return total;
}

void ReleaseCache::set_active_sha256(std::string sha256) {
  if (!sha256.empty() && !is_lower_hex_string(sha256, 64))
    throw Problem(ErrorCode::Invalid,
                  "active sha256 must be empty or 64 lowercase hex chars");
  std::lock_guard<std::mutex> lock(impl_->mu);
  impl_->active_sha256 = std::move(sha256);
}

std::string ReleaseCache::active_sha256() const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->active_sha256;
}

ReleaseManifest ReleaseCache::publish_local(
    const std::string &binary_path, std::string_view manifest_json,
    const TrustedReleaseKeys &trusted_keys, const HostReleaseCaps &host_caps,
    uint64_t now_ms, const ReleaseTrustStore *trust_store, bool allow_same_seq,
    bool defer_publication) {
  ManifestVerifyResult vr =
      trust_store
          ? trust_store->verify_manifest(manifest_json, trusted_keys, host_caps,
                                         now_ms, allow_same_seq)
          : verify_manifest_stateless(manifest_json, trusted_keys, host_caps,
                                      now_ms);
  if (!vr.ok)
    throw Problem(ErrorCode::Invalid,
                  "release manifest verification failed: " + vr.error);

  const ReleaseManifest &manifest = *vr.manifest;
  std::string canonical = canonical_signed_manifest_json(manifest) + "\n";

  Fd src_fd(::open(binary_path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK));
  if (src_fd.fd < 0)
    throw Problem(ErrorCode::Io,
                  "open binary " + binary_path + ": " + std::strerror(errno));
  struct stat st {};
  if (::fstat(src_fd.fd, &st) < 0 || !S_ISREG(st.st_mode))
    throw Problem(ErrorCode::Invalid, "binary_path must be a regular file");
  if (st.st_size <= 0 || static_cast<uint64_t>(st.st_size) != manifest.size)
    throw Problem(ErrorCode::Invalid,
                  "binary file size does not match manifest size");

  std::lock_guard<std::mutex> lock(impl_->mu);
  impl_->ensure_dirs_locked();
  impl_->evict_for_space_locked(manifest.size + canonical.size(),
                                manifest.sha256);

  fs::path stage_dir = impl_->cache_root() /
                       (".stage-" + manifest.sha256.substr(0, 12) + "-" +
                        crypto::random_hex(6));
  std::error_code ec;
  fs::create_directories(stage_dir, ec);
  if (ec)
    throw Problem(ErrorCode::Io, "create staging dir: " + ec.message());

  try {
    fs::path staged_bin = stage_dir / "side2d.bin";
    Fd dst_fd(::open(staged_bin.c_str(),
                     O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                     0755));
    if (dst_fd.fd < 0)
      throw Problem(ErrorCode::Io,
                    "create staged binary: " + std::string(std::strerror(errno)));

    auto copied = copy_and_hash_streaming(src_fd.fd, dst_fd.fd, binary_path,
                                          staged_bin.string(),
                                          kMaxReleaseBinaryBytes);
    if (copied.size != manifest.size || copied.sha256_hex != manifest.sha256)
      throw Problem(ErrorCode::Invalid,
                    "binary SHA-256 or size mismatch against manifest");

    if (::fchmod(dst_fd.fd, 0755) < 0)
      throw Problem(ErrorCode::Io, "fchmod staged binary 0755: " +
                                       std::string(std::strerror(errno)));
    if (::fsync(dst_fd.fd) < 0)
      throw Problem(ErrorCode::Io, "fsync staged binary: " +
                                       std::string(std::strerror(errno)));
    dst_fd = Fd{};

    if (defer_publication)
      write_file_atomic(stage_dir / ".pending", "", 0600);
    write_file_atomic(stage_dir / "manifest.json", canonical, 0644);
    impl_->promote_staged_dir_locked(stage_dir,
                                     impl_->entry_dir(manifest.sha256));
  } catch (...) {
    fs::remove_all(stage_dir, ec);
    throw;
  }

  return manifest;
}

void ReleaseCache::make_available(const ReleaseManifest &accepted) {
  if (!is_lower_hex_string(accepted.sha256, 64))
    throw Problem(ErrorCode::Invalid, "invalid release sha256");
  std::lock_guard lock(impl_->mu);
  auto dir = impl_->entry_dir(accepted.sha256);
  auto meta = impl_->inspect_entry_locked(dir, accepted.sha256);
  if (!meta || canonical_signed_manifest_json(meta->entry.manifest) !=
                   canonical_signed_manifest_json(accepted))
    throw Problem(ErrorCode::Invalid,
                  "cached release changed before acceptance");
  if (::unlink((dir / ".pending").c_str()) != 0 && errno != ENOENT)
    throw Problem(ErrorCode::Io, "cannot mark cached release available");
  sync_dir_best_effort(dir);
}

ReleaseChunk ReleaseCache::read_chunk(std::string_view sha256, uint64_t offset,
                                      size_t max_bytes) const {
  if (!is_lower_hex_string(sha256, 64))
    throw Problem(ErrorCode::Invalid, "invalid release sha256");

  size_t clamped = std::min(max_bytes, kMaxReleaseChunkBytes);
  fs::path bin_path = impl_->entry_dir(sha256) / "side2d.bin";

  std::unique_lock lock(impl_->mu);
  if (!impl_->available_locked(sha256))
    throw Problem(ErrorCode::Missing, "release pending acceptance");
  Fd fd(
      ::open(bin_path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
  lock.unlock();
  if (fd.fd < 0) {
    if (errno == ENOENT)
      throw Problem(ErrorCode::Missing, "cached release not found");
    throw Problem(ErrorCode::Io,
                  "open cached binary: " + std::string(std::strerror(errno)));
  }
  struct stat st {};
  if (::fstat(fd.fd, &st) < 0 || !S_ISREG(st.st_mode))
    throw Problem(ErrorCode::Invalid, "cached release binary is not a file");

  uint64_t total_size = static_cast<uint64_t>(st.st_size);
  if (offset > total_size)
    throw Problem(ErrorCode::Invalid,
                  "read_chunk offset exceeds binary size");

  uint64_t remaining = total_size - offset;
  size_t to_read =
      static_cast<size_t>(std::min<uint64_t>(remaining, clamped));

  ReleaseChunk chunk;
  chunk.offset = offset;
  chunk.total_size = total_size;
  chunk.data.resize(to_read);

  size_t got = 0;
  while (got < to_read) {
    ssize_t n =
        ::pread(fd.fd, chunk.data.data() + got, to_read - got,
                static_cast<off_t>(offset + got));
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0)
      throw Problem(ErrorCode::Io,
                    "pread cached binary: " + std::string(std::strerror(errno)));
    if (n == 0)
      break;
    got += static_cast<size_t>(n);
  }
  chunk.data.resize(got);
  chunk.eof = (offset + got >= total_size);
  return chunk;
}

void ReleaseCache::begin_download(std::string_view sha256,
                                  uint64_t expected_size) {
  if (!is_lower_hex_string(sha256, 64))
    throw Problem(ErrorCode::Invalid, "invalid download sha256");
  if (expected_size == 0 || expected_size > kMaxReleaseBinaryBytes)
    throw Problem(ErrorCode::Limit,
                  "download expected_size out of allowed bounds");

  std::lock_guard<std::mutex> lock(impl_->mu);
  if (expected_size > impl_->max_bytes)
    throw Problem(ErrorCode::Limit,
                  "download expected_size exceeds release cache disk cap");
  impl_->ensure_dirs_locked();

  fs::path part = impl_->part_file(sha256);
  ::unlink(part.c_str());
  Fd fd(::open(part.c_str(),
               O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600));
  if (fd.fd < 0)
    throw Problem(ErrorCode::Io,
                  "create download part file: " +
                      std::string(std::strerror(errno)));
  if (::fchmod(fd.fd, 0600) < 0)
    throw Problem(ErrorCode::Io, "fchmod download part file: " +
                                     std::string(std::strerror(errno)));

  Impl::DownloadSession sess;
  sess.expected_size = expected_size;
  sess.part_path = std::move(part);
  impl_->downloads[std::string(sha256)] = std::move(sess);
}

void ReleaseCache::write_chunk(std::string_view sha256, uint64_t offset,
                               std::span<const uint8_t> data) {
  if (!is_lower_hex_string(sha256, 64))
    throw Problem(ErrorCode::Invalid, "invalid download sha256");
  if (data.size() > kMaxReleaseChunkBytes)
    throw Problem(ErrorCode::Limit,
                  "write_chunk exceeds 256 KiB chunk limit");

  std::lock_guard<std::mutex> lock(impl_->mu);
  auto it = impl_->downloads.find(std::string(sha256));
  if (it == impl_->downloads.end())
    throw Problem(ErrorCode::Missing,
                  "no active download for sha256: " + std::string(sha256));

  auto &sess = it->second;
  if (offset > sess.expected_size ||
      static_cast<uint64_t>(data.size()) > (sess.expected_size - offset))
    throw Problem(ErrorCode::Invalid,
                  "write_chunk offset/length exceeds expected_size");

  if (data.empty())
    return;

  Fd fd(::open(sess.part_path.c_str(), O_WRONLY | O_CLOEXEC | O_NOFOLLOW));
  if (fd.fd < 0)
    throw Problem(ErrorCode::Io, "open download part file: " +
                                     std::string(std::strerror(errno)));

  size_t written = 0;
  while (written < data.size()) {
    ssize_t n =
        ::pwrite(fd.fd, data.data() + written, data.size() - written,
                 static_cast<off_t>(offset + written));
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      throw Problem(ErrorCode::Io, "pwrite download part file: " +
                                       std::string(std::strerror(errno)));
    written += static_cast<size_t>(n);
  }

  sess.add_interval(offset, offset + static_cast<uint64_t>(data.size()));
}

void ReleaseCache::abort_download(std::string_view sha256) {
  std::lock_guard<std::mutex> lock(impl_->mu);
  auto it = impl_->downloads.find(std::string(sha256));
  if (it != impl_->downloads.end()) {
    ::unlink(it->second.part_path.c_str());
    impl_->downloads.erase(it);
  }
}

ReleaseManifest ReleaseCache::finalize_download(
    std::string_view sha256, uint64_t expected_size,
    std::string_view manifest_json, const TrustedReleaseKeys &trusted_keys,
    const HostReleaseCaps &host_caps, uint64_t now_ms,
    const ReleaseTrustStore *trust_store, bool allow_same_seq,
    bool defer_publication) {
  if (!is_lower_hex_string(sha256, 64))
    throw Problem(ErrorCode::Invalid, "invalid download sha256");

  std::lock_guard<std::mutex> lock(impl_->mu);
  auto it = impl_->downloads.find(std::string(sha256));
  if (it == impl_->downloads.end())
    throw Problem(ErrorCode::Missing,
                  "no active download for sha256: " + std::string(sha256));

  Impl::DownloadSession sess = std::move(it->second);
  impl_->downloads.erase(it);

  auto cleanup_part = [&]() { ::unlink(sess.part_path.c_str()); };

  try {
    if (sess.expected_size != expected_size)
      throw Problem(ErrorCode::Invalid,
                    "finalize_download expected_size mismatch");
    if (!sess.is_complete())
      throw Problem(ErrorCode::Invalid,
                    "download is truncated or missing byte ranges");

    ManifestVerifyResult vr =
        trust_store
            ? trust_store->verify_manifest(manifest_json, trusted_keys,
                                           host_caps, now_ms, allow_same_seq)
            : verify_manifest_stateless(manifest_json, trusted_keys, host_caps,
                                        now_ms);
    if (!vr.ok)
      throw Problem(ErrorCode::Invalid,
                    "release manifest verification failed: " + vr.error);

    const ReleaseManifest &manifest = *vr.manifest;
    if (manifest.sha256 != sha256 || manifest.size != expected_size)
      throw Problem(ErrorCode::Invalid,
                    "manifest sha256/size does not match downloaded binary");

    Fd part_fd(
        ::open(sess.part_path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW));
    if (part_fd.fd < 0)
      throw Problem(ErrorCode::Io, "open part file for verification: " +
                                       std::string(std::strerror(errno)));

    auto digest = hash_fd_streaming(part_fd.fd, sess.part_path.string(),
                                    kMaxReleaseBinaryBytes);
    if (digest.size != expected_size || digest.sha256_hex != sha256)
      throw Problem(ErrorCode::Invalid,
                    "downloaded binary SHA-256 or size mismatch");

    std::string canonical = canonical_signed_manifest_json(manifest) + "\n";
    impl_->evict_for_space_locked(manifest.size + canonical.size(),
                                  manifest.sha256);

    if (::fchmod(part_fd.fd, 0755) < 0)
      throw Problem(ErrorCode::Io, "fchmod downloaded binary 0755: " +
                                       std::string(std::strerror(errno)));
    if (::fsync(part_fd.fd) < 0)
      throw Problem(ErrorCode::Io, "fsync downloaded binary: " +
                                       std::string(std::strerror(errno)));
    part_fd = Fd{};

    fs::path stage_dir = impl_->cache_root() /
                         (".stage-" + manifest.sha256.substr(0, 12) + "-" +
                          crypto::random_hex(6));
    std::error_code ec;
    fs::create_directories(stage_dir, ec);
    if (ec)
      throw Problem(ErrorCode::Io, "create staging dir: " + ec.message());

    try {
      fs::path staged_bin = stage_dir / "side2d.bin";
      if (::rename(sess.part_path.c_str(), staged_bin.c_str()) < 0)
        throw Problem(ErrorCode::Io,
                      "move verified part into staging dir: " +
                          std::string(std::strerror(errno)));
      if (defer_publication)
        write_file_atomic(stage_dir / ".pending", "", 0600);
      write_file_atomic(stage_dir / "manifest.json", canonical, 0644);
      impl_->promote_staged_dir_locked(stage_dir,
                                       impl_->entry_dir(manifest.sha256));
    } catch (...) {
      fs::remove_all(stage_dir, ec);
      throw;
    }

    return manifest;
  } catch (...) {
    cleanup_part();
    throw;
  }
}

std::optional<CachedRelease> ReleaseCache::get(std::string_view sha256) const {
  if (!is_lower_hex_string(sha256, 64))
    return std::nullopt;
  std::lock_guard<std::mutex> lock(impl_->mu);
  auto meta =
      impl_->inspect_entry_locked(impl_->entry_dir(sha256), std::string(sha256));
  if (!meta)
    return std::nullopt;
  return meta->entry;
}

std::vector<CachedRelease> ReleaseCache::list() const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  auto metas = impl_->scan_entries_locked();
  std::vector<CachedRelease> out;
  out.reserve(metas.size());
  for (auto &m : metas)
    out.push_back(std::move(m.entry));
  std::sort(out.begin(), out.end(),
            [](const CachedRelease &a, const CachedRelease &b) {
              if (a.manifest.release_seq != b.manifest.release_seq)
                return a.manifest.release_seq > b.manifest.release_seq;
              return a.manifest.sha256 < b.manifest.sha256;
            });
  return out;
}

std::optional<CachedRelease> ReleaseCache::latest_for(
    std::string_view channel, std::string_view target_os,
    std::string_view target_arch, const ReleaseTrustStore *trust_store) const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  std::optional<CachedRelease> best;
  for (auto &meta : impl_->scan_entries_locked()) {
    const auto &m = meta.entry.manifest;
    if (m.channel != channel || m.target_os != target_os ||
        m.target_arch != target_arch)
      continue;
    if (!impl_->available_locked(m.sha256) ||
        (trust_store && trust_store->is_quarantined(m.sha256)))
      continue;
    if (!best || m.release_seq > best->manifest.release_seq)
      best = std::move(meta.entry);
  }
  return best;
}

} // namespace side2
