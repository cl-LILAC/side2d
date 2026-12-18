#include "daemon/crypto.hpp"
#include "shared/io.hpp"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <mutex>
#include <nlohmann/json.hpp>
#include <openssl/bio.h>
#include <openssl/buffer.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace side2 {
namespace {
namespace fs = std::filesystem;
using json = nlohmann::json;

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
struct X509Deleter {
  void operator()(X509 *p) const noexcept { X509_free(p); }
};
struct X509NameDeleter {
  void operator()(X509_NAME *p) const noexcept { X509_NAME_free(p); }
};
struct SslCtxDeleter {
  void operator()(SSL_CTX *p) const noexcept { SSL_CTX_free(p); }
};
struct SslDeleter {
  void operator()(SSL *p) const noexcept { SSL_free(p); }
};

using BioPtr = std::unique_ptr<BIO, BioDeleter>;
using EvpPkeyPtr = std::unique_ptr<EVP_PKEY, EvpPkeyDeleter>;
using EvpPkeyCtxPtr = std::unique_ptr<EVP_PKEY_CTX, EvpPkeyCtxDeleter>;
using EvpMdCtxPtr = std::unique_ptr<EVP_MD_CTX, EvpMdCtxDeleter>;
using X509Ptr = std::unique_ptr<X509, X509Deleter>;
using X509NamePtr = std::unique_ptr<X509_NAME, X509NameDeleter>;
using SslCtxPtr = std::unique_ptr<SSL_CTX, SslCtxDeleter>;
using SslPtr = std::unique_ptr<SSL, SslDeleter>;

int no_password_cb(char *, int, int, void *) { return 0; }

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

std::string pkey_to_public_pem(EVP_PKEY *pkey) {
  BioPtr bio(BIO_new(BIO_s_mem()));
  if (!bio || PEM_write_bio_PUBKEY(bio.get(), pkey) != 1)
    throw Problem(ErrorCode::Invalid,
                  "failed to encode Ed25519 public key PEM: " +
                      drain_openssl_errors());
  return bio_to_string(bio.get());
}

std::string pkey_to_private_pem(EVP_PKEY *pkey) {
  BioPtr bio(BIO_new(BIO_s_mem()));
  if (!bio ||
      PEM_write_bio_PrivateKey(bio.get(), pkey, nullptr, nullptr, 0, nullptr,
                               nullptr) != 1)
    throw Problem(ErrorCode::Invalid,
                  "failed to encode Ed25519 private key PEM: " +
                      drain_openssl_errors());
  return bio_to_string(bio.get());
}

std::string x509_to_pem(X509 *cert) {
  BioPtr bio(BIO_new(BIO_s_mem()));
  if (!bio || PEM_write_bio_X509(bio.get(), cert) != 1)
    throw Problem(ErrorCode::Invalid,
                  "failed to encode X.509 cert PEM: " + drain_openssl_errors());
  return bio_to_string(bio.get());
}

EvpPkeyPtr parse_private_key_pem(std::string_view pem,
                                 bool require_ed25519 = true) {
  ERR_clear_error();
  if (pem.empty() || pem.size() > 64 * 1024)
    throw Problem(ErrorCode::Invalid, "invalid private key PEM size");
  BioPtr bio(BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())));
  if (!bio)
    throw Problem(ErrorCode::Io, "failed to allocate BIO");
  EvpPkeyPtr pkey(
      PEM_read_bio_PrivateKey(bio.get(), nullptr, &no_password_cb, nullptr));
  if (!pkey)
    throw Problem(ErrorCode::Invalid,
                  "failed to parse private key PEM: " + drain_openssl_errors());
  if (require_ed25519 && EVP_PKEY_get_base_id(pkey.get()) != EVP_PKEY_ED25519)
    throw Problem(ErrorCode::Invalid, "private key is not Ed25519");
  return pkey;
}

EvpPkeyPtr parse_public_key_pem(std::string_view pem) {
  ERR_clear_error();
  if (pem.empty() || pem.size() > 64 * 1024)
    throw Problem(ErrorCode::Invalid, "invalid public key PEM size");
  BioPtr bio(BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())));
  if (!bio)
    throw Problem(ErrorCode::Io, "failed to allocate BIO");
  EvpPkeyPtr pkey(
      PEM_read_bio_PUBKEY(bio.get(), nullptr, &no_password_cb, nullptr));
  if (!pkey)
    throw Problem(ErrorCode::Invalid,
                  "failed to parse public key PEM: " + drain_openssl_errors());
  if (EVP_PKEY_get_base_id(pkey.get()) != EVP_PKEY_ED25519)
    throw Problem(ErrorCode::Invalid, "public key is not Ed25519");
  return pkey;
}

X509Ptr parse_x509_pem(std::string_view pem) {
  ERR_clear_error();
  if (pem.empty() || pem.size() > 64 * 1024)
    throw Problem(ErrorCode::Invalid, "invalid X.509 cert PEM size");
  BioPtr bio(BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())));
  if (!bio)
    throw Problem(ErrorCode::Io, "failed to allocate BIO");
  X509Ptr cert(PEM_read_bio_X509(bio.get(), nullptr, &no_password_cb, nullptr));
  if (!cert)
    throw Problem(ErrorCode::Invalid,
                  "failed to parse X.509 cert PEM: " + drain_openssl_errors());
  return cert;
}

std::string spki_fingerprint_from_pkey(EVP_PKEY *pkey) {
  if (!pkey || EVP_PKEY_get_base_id(pkey) != EVP_PKEY_ED25519)
    throw Problem(ErrorCode::Invalid, "expected Ed25519 key for SPKI hash");
  ERR_clear_error();
  int der_len = i2d_PUBKEY(pkey, nullptr);
  if (der_len <= 0)
    throw Problem(ErrorCode::Invalid,
                  "failed to compute SPKI DER length: " +
                      drain_openssl_errors());
  std::vector<uint8_t> der(static_cast<size_t>(der_len));
  unsigned char *p = der.data();
  int written = i2d_PUBKEY(pkey, &p);
  if (written != der_len)
    throw Problem(ErrorCode::Invalid, "SPKI DER encoding mismatch");
  return crypto::sha256_hex(std::span<const uint8_t>(der));
}

X509Ptr generate_self_signed_cert(EVP_PKEY *pkey,
                                  std::string_view fingerprint_hex) {
  ERR_clear_error();
  X509Ptr cert(X509_new());
  if (!cert)
    throw Problem(ErrorCode::Io, "X509_new failed");
  if (X509_set_version(cert.get(), 2) != 1)
    throw Problem(ErrorCode::Io, "X509_set_version failed");

  uint64_t serial = 0;
  auto rnd = crypto::random_bytes(sizeof(serial));
  std::memcpy(&serial, rnd.data(), sizeof(serial));
  serial &= 0x7FFFFFFFFFFFFFFFULL;
  if (serial == 0)
    serial = 1;
  if (ASN1_INTEGER_set_uint64(X509_get_serialNumber(cert.get()), serial) != 1)
    throw Problem(ErrorCode::Io, "ASN1_INTEGER_set_uint64 failed");

  // Allow 5 minutes of clock skew on notBefore; valid for 10 years.
  constexpr long kTenYearsSec = 10L * 365L * 24L * 3600L;
  if (!X509_gmtime_adj(X509_getm_notBefore(cert.get()), -300) ||
      !X509_gmtime_adj(X509_getm_notAfter(cert.get()), kTenYearsSec))
    throw Problem(ErrorCode::Io, "failed to set certificate validity window");

  if (X509_set_pubkey(cert.get(), pkey) != 1)
    throw Problem(ErrorCode::Io, "X509_set_pubkey failed");

  std::string cn = "side2-host-" + short_fingerprint(fingerprint_hex);
  X509NamePtr name(X509_NAME_new());
  if (!name ||
      X509_NAME_add_entry_by_txt(
          name.get(), "CN", MBSTRING_ASC,
          reinterpret_cast<const unsigned char *>(cn.data()),
          static_cast<int>(cn.size()), -1, 0) != 1 ||
      X509_set_subject_name(cert.get(), name.get()) != 1 ||
      X509_set_issuer_name(cert.get(), name.get()) != 1)
    throw Problem(ErrorCode::Io, "failed to set certificate subject/issuer CN");

  // Ed25519 requires nullptr digest in X509_sign.
  if (X509_sign(cert.get(), pkey, nullptr) <= 0)
    throw Problem(ErrorCode::Io,
                  "X509_sign(Ed25519) failed: " + drain_openssl_errors());
  return cert;
}

std::vector<uint8_t> build_domain_message(std::string_view domain,
                                          std::span<const uint8_t> payload) {
  static constexpr std::string_view kPrefix = "side2:";
  std::vector<uint8_t> msg;
  msg.reserve(kPrefix.size() + domain.size() + 1 + payload.size());
  msg.insert(msg.end(), kPrefix.begin(), kPrefix.end());
  msg.insert(msg.end(), domain.begin(), domain.end());
  msg.push_back(0);
  msg.insert(msg.end(), payload.begin(), payload.end());
  return msg;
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

  std::string tmp_path = path.string() + ".tmp." + std::to_string(getpid()) +
                         "." + crypto::random_hex(6);
  Fd fd(open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
             mode));
  if (fd.fd < 0)
    throw Problem(ErrorCode::Io,
                  "open temp file " + tmp_path + ": " + strerror(errno));

  auto cleanup_and_throw = [&](const std::string &msg) -> void {
    fd = Fd{};
    unlink(tmp_path.c_str());
    throw Problem(ErrorCode::Io, msg);
  };

  if (fchmod(fd.fd, mode) < 0)
    cleanup_and_throw("fchmod " + tmp_path + ": " + strerror(errno));

  size_t off = 0;
  while (off < content.size()) {
    ssize_t n = write(fd.fd, content.data() + off, content.size() - off);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      cleanup_and_throw("write " + tmp_path + ": " + strerror(errno));
    off += static_cast<size_t>(n);
  }

  if (fsync(fd.fd) < 0)
    cleanup_and_throw("fsync " + tmp_path + ": " + strerror(errno));

  int raw_fd = std::exchange(fd.fd, -1);
  if (close(raw_fd) < 0) {
    unlink(tmp_path.c_str());
    throw Problem(ErrorCode::Io,
                  "close " + tmp_path + ": " + strerror(errno));
  }

  if (rename(tmp_path.c_str(), path.c_str()) < 0) {
    int e = errno;
    unlink(tmp_path.c_str());
    throw Problem(ErrorCode::Io, "rename " + tmp_path + " -> " + path.string() +
                                     ": " + strerror(e));
  }

  if (!parent.empty()) {
    Fd dir_fd(open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (dir_fd.fd >= 0)
      (void)fsync(dir_fd.fd);
  }
}

std::optional<std::string> read_regular_file(const fs::path &path,
                                             bool require_private_mode,
                                             size_t max_bytes = 2 * 1024 * 1024) {
  Fd fd(open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
  if (fd.fd < 0) {
    if (errno == ENOENT)
      return std::nullopt;
    throw Problem(ErrorCode::Io,
                  "open " + path.string() + ": " + strerror(errno));
  }
  struct stat st {};
  if (fstat(fd.fd, &st) < 0)
    throw Problem(ErrorCode::Io,
                  "fstat " + path.string() + ": " + strerror(errno));
  if (!S_ISREG(st.st_mode))
    throw Problem(ErrorCode::Invalid,
                  "expected regular file at " + path.string());
  if (require_private_mode && st.st_uid != geteuid())
    throw Problem(ErrorCode::Invalid, "private key must be owned by this user");
  if (require_private_mode && (st.st_mode & 0077) != 0)
    throw Problem(ErrorCode::Invalid,
                  "private key file " + path.string() +
                      " must have 0600 permissions (no group/other bits)");
  if (st.st_size < 0 || static_cast<size_t>(st.st_size) > max_bytes)
    throw Problem(ErrorCode::Limit, "file exceeds size limit: " + path.string());

  std::string out;
  out.reserve(static_cast<size_t>(st.st_size));
  char buf[8192];
  for (;;) {
    ssize_t n = read(fd.fd, buf, sizeof(buf));
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0)
      throw Problem(ErrorCode::Io,
                    "read " + path.string() + ": " + strerror(errno));
    if (n == 0)
      break;
    if (out.size() + static_cast<size_t>(n) > max_bytes)
      throw Problem(ErrorCode::Limit,
                    "file grew beyond size limit: " + path.string());
    out.append(buf, static_cast<size_t>(n));
  }
  return out;
}

} // namespace

// ---------------------------------------------------------------------------
// Low-level cryptographic utilities
// ---------------------------------------------------------------------------

namespace crypto {

std::array<uint8_t, 32> sha256_bytes(std::span<const uint8_t> data) {
  std::array<uint8_t, 32> out{};
  unsigned int out_len = 0;
  ERR_clear_error();
  if (EVP_Digest(data.data(), data.size(), out.data(), &out_len, EVP_sha256(),
                 nullptr) != 1 ||
      out_len != out.size())
    throw Problem(ErrorCode::Io, "EVP_Digest(SHA-256) failed");
  return out;
}

std::string sha256_hex(std::span<const uint8_t> data) {
  auto digest = sha256_bytes(data);
  return hex_encode(std::span<const uint8_t>(digest));
}

std::string sha256_hex(std::string_view data) {
  return sha256_hex(std::span<const uint8_t>(
      reinterpret_cast<const uint8_t *>(data.data()), data.size()));
}

std::string hex_encode(std::span<const uint8_t> data) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(data.size() * 2);
  for (uint8_t b : data) {
    out.push_back(kHex[(b >> 4) & 0x0F]);
    out.push_back(kHex[b & 0x0F]);
  }
  return out;
}

std::optional<std::vector<uint8_t>> hex_decode(std::string_view hex) {
  if ((hex.size() % 2) != 0)
    return std::nullopt;
  auto nibble = [](char c) -> int {
    if (c >= '0' && c <= '9')
      return c - '0';
    if (c >= 'a' && c <= 'f')
      return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F')
      return 10 + (c - 'A');
    return -1;
  };
  std::vector<uint8_t> out;
  out.reserve(hex.size() / 2);
  for (size_t i = 0; i < hex.size(); i += 2) {
    int hi = nibble(hex[i]);
    int lo = nibble(hex[i + 1]);
    if (hi < 0 || lo < 0)
      return std::nullopt;
    out.push_back(static_cast<uint8_t>((hi << 4) | lo));
  }
  return out;
}

bool constant_time_equal(std::string_view a, std::string_view b) {
  if (a.size() != b.size())
    return false;
  if (a.empty())
    return true;
  return CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
}

std::vector<uint8_t> random_bytes(size_t count) {
  std::vector<uint8_t> out(count);
  if (count == 0)
    return out;
  if (count > static_cast<size_t>(INT_MAX))
    throw Problem(ErrorCode::Limit, "random_bytes count too large");
  ERR_clear_error();
  if (RAND_bytes(out.data(), static_cast<int>(count)) != 1)
    throw Problem(ErrorCode::Io,
                  "RAND_bytes failed: " + drain_openssl_errors());
  return out;
}

std::string random_hex(size_t num_bytes) {
  auto bytes = random_bytes(num_bytes);
  return hex_encode(std::span<const uint8_t>(bytes));
}

} // namespace crypto

std::string spki_fingerprint_from_pubkey_pem(std::string_view pubkey_pem) {
  auto pkey = parse_public_key_pem(pubkey_pem);
  return spki_fingerprint_from_pkey(pkey.get());
}

std::string short_fingerprint(std::string_view fingerprint_hex) {
  return std::string(fingerprint_hex.substr(0, 16));
}

std::string derive_short_code(std::string_view inviter_fingerprint,
                              std::string_view invite_id,
                              std::string_view secret_sha256) {
  std::string material;
  material.reserve(32 + inviter_fingerprint.size() + invite_id.size() +
                   secret_sha256.size());
  material += "side2:mesh-short-code:";
  material += inviter_fingerprint;
  material.push_back(':');
  material += invite_id;
  material.push_back(':');
  material += secret_sha256;

  auto digest = crypto::sha256_bytes(std::span<const uint8_t>(
      reinterpret_cast<const uint8_t *>(material.data()), material.size()));
  // Crockford-like unambiguous uppercase alphabet (no 0/O, 1/I/L).
  static constexpr char kAlpha[] = "23456789ABCDEFGHJKMNPQRSTUVWXYZ";
  constexpr size_t kAlphaLen = sizeof(kAlpha) - 1;
  std::string code;
  code.reserve(9);
  for (size_t i = 0; i < 8; ++i) {
    if (i == 4)
      code.push_back('-');
    code.push_back(kAlpha[digest[i] % kAlphaLen]);
  }
  return code;
}

// ---------------------------------------------------------------------------
// HostIdentity
// ---------------------------------------------------------------------------

std::string strip_trailing_slashes(std::string path) {
  while (path.size() > 1 && path.back() == '/')
    path.pop_back();
  return path;
}

HostIdentity HostIdentity::load_or_create(const std::string &state_dir_in,
                                          const std::string &host_label) {
  std::string state_dir = strip_trailing_slashes(state_dir_in);
  if (state_dir.empty())
    throw Problem(ErrorCode::Invalid, "state_dir must not be empty");
  private_directory(state_dir);

  fs::path dir(state_dir);
  fs::path key_path = dir / "host.key";
  fs::path pub_path = dir / "host.pub";
  fs::path crt_path = dir / "host.crt";

  HostIdentity id;
  id.state_dir = state_dir;
  id.host_label = host_label;

  auto existing_key = read_regular_file(key_path, /*require_private_mode=*/true);
  if (existing_key) {
    auto pkey = parse_private_key_pem(*existing_key);
    id.private_key_pem = *existing_key;
    id.public_key_pem = pkey_to_public_pem(pkey.get());
    id.fingerprint_hex = spki_fingerprint_from_pkey(pkey.get());

    auto existing_pub =
        read_regular_file(pub_path, /*require_private_mode=*/false);
    if (!existing_pub) {
      write_file_atomic(pub_path, id.public_key_pem, 0644);
    } else {
      std::string pub_fp = spki_fingerprint_from_pubkey_pem(*existing_pub);
      if (pub_fp != id.fingerprint_hex)
        throw Problem(ErrorCode::Invalid,
                      "host.pub fingerprint does not match host.key");
      id.public_key_pem = *existing_pub;
    }

    auto existing_crt =
        read_regular_file(crt_path, /*require_private_mode=*/false);
    if (!existing_crt) {
      auto cert = generate_self_signed_cert(pkey.get(), id.fingerprint_hex);
      id.cert_pem = x509_to_pem(cert.get());
      write_file_atomic(crt_path, id.cert_pem, 0644);
    } else {
      auto cert = parse_x509_pem(*existing_crt);
      EVP_PKEY *cert_pkey = X509_get0_pubkey(cert.get());
      if (!cert_pkey ||
          spki_fingerprint_from_pkey(cert_pkey) != id.fingerprint_hex)
        throw Problem(ErrorCode::Invalid,
                      "host.crt public key does not match host.key");
      id.cert_pem = *existing_crt;
    }
    return id;
  }

  // Generate fresh Ed25519 keypair + self-signed certificate atomically.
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

  id.private_key_pem = pkey_to_private_pem(pkey.get());
  id.public_key_pem = pkey_to_public_pem(pkey.get());
  id.fingerprint_hex = spki_fingerprint_from_pkey(pkey.get());

  auto cert = generate_self_signed_cert(pkey.get(), id.fingerprint_hex);
  id.cert_pem = x509_to_pem(cert.get());

  write_file_atomic(key_path, id.private_key_pem, 0600);
  write_file_atomic(pub_path, id.public_key_pem, 0644);
  write_file_atomic(crt_path, id.cert_pem, 0644);
  return id;
}

std::array<uint8_t, 64>
HostIdentity::ed25519_sign(std::string_view domain,
                           std::span<const uint8_t> payload) const {
  if (domain.empty() || domain.find('\0') != std::string_view::npos)
    throw Problem(ErrorCode::Invalid,
                  "signature domain must be non-empty without NUL bytes");
  auto pkey = parse_private_key_pem(private_key_pem);
  auto msg = build_domain_message(domain, payload);

  ERR_clear_error();
  EvpMdCtxPtr md_ctx(EVP_MD_CTX_new());
  if (!md_ctx)
    throw Problem(ErrorCode::Io, "EVP_MD_CTX_new failed");
  if (EVP_DigestSignInit(md_ctx.get(), nullptr, nullptr, nullptr, pkey.get()) !=
      1)
    throw Problem(ErrorCode::Io,
                  "EVP_DigestSignInit failed: " + drain_openssl_errors());

  std::array<uint8_t, 64> sig{};
  size_t sig_len = sig.size();
  if (EVP_DigestSign(md_ctx.get(), sig.data(), &sig_len, msg.data(),
                     msg.size()) != 1 ||
      sig_len != sig.size())
    throw Problem(ErrorCode::Io,
                  "EVP_DigestSign failed: " + drain_openssl_errors());
  return sig;
}

std::array<uint8_t, 64>
HostIdentity::ed25519_sign(std::string_view domain,
                           std::string_view payload) const {
  return ed25519_sign(
      domain, std::span<const uint8_t>(
                  reinterpret_cast<const uint8_t *>(payload.data()),
                  payload.size()));
}

bool HostIdentity::ed25519_verify(std::string_view pubkey_pem,
                                  std::string_view domain,
                                  std::span<const uint8_t> payload,
                                  std::span<const uint8_t> sig) {
  if (domain.empty() || domain.find('\0') != std::string_view::npos)
    return false;
  if (sig.size() != 64)
    return false;
  try {
    auto pkey = parse_public_key_pem(pubkey_pem);
    auto msg = build_domain_message(domain, payload);

    ERR_clear_error();
    EvpMdCtxPtr md_ctx(EVP_MD_CTX_new());
    if (!md_ctx)
      return false;
    if (EVP_DigestVerifyInit(md_ctx.get(), nullptr, nullptr, nullptr,
                             pkey.get()) != 1)
      return false;
    return EVP_DigestVerify(md_ctx.get(), sig.data(), sig.size(), msg.data(),
                            msg.size()) == 1;
  } catch (...) {
    return false;
  }
}

bool HostIdentity::ed25519_verify(std::string_view pubkey_pem,
                                  std::string_view domain,
                                  std::string_view payload,
                                  std::span<const uint8_t> sig) {
  return ed25519_verify(
      pubkey_pem, domain,
      std::span<const uint8_t>(
          reinterpret_cast<const uint8_t *>(payload.data()), payload.size()),
      sig);
}

// ---------------------------------------------------------------------------
// KnownPeersStore
// ---------------------------------------------------------------------------

struct KnownPeersStore::Impl {
  std::string state_dir;
  std::string local_fingerprint;
  mutable std::mutex mu;
  std::vector<PeerPinRecord> peers;
  std::vector<MeshInvite> invites;

  fs::path file_path() const { return fs::path(state_dir) / "known_peers.json"; }

  void save_locked() const {
    private_directory(state_dir);
    json root;
    root["schema_version"] = 1;

    json jpeers = json::array();
    for (const auto &p : peers) {
      jpeers.push_back(json{
          {"peer_id", p.peer_id},
          {"label", p.label},
          {"pubkey_pem", p.pubkey_pem},
          {"fingerprint", p.fingerprint},
          {"endpoints", p.endpoints},
          {"allowed_scopes", p.allowed_scopes},
          {"paired_at_ms", p.paired_at_ms},
          {"revoked_at_ms", p.revoked_at_ms},
      });
    }
    root["peers"] = std::move(jpeers);

    json jinvites = json::array();
    for (const auto &inv : invites) {
      jinvites.push_back(json{
          {"invite_id", inv.invite_id},
          {"label", inv.label},
          {"secret_sha256", inv.secret_sha256},
          {"scopes", inv.scopes},
          {"created_at_ms", inv.created_at_ms},
          {"expires_at_ms", inv.expires_at_ms},
          {"consumed", inv.consumed},
          {"consumed_at_ms", inv.consumed_at_ms},
          {"consumed_by_fingerprint", inv.consumed_by_fingerprint},
      });
    }
    root["invites"] = std::move(jinvites);

    write_file_atomic(file_path(), root.dump(2) + "\n", 0600);
  }
};

KnownPeersStore::KnownPeersStore(std::string state_dir,
                                 std::string local_fingerprint)
    : impl_(std::make_unique<Impl>()) {
  impl_->state_dir = strip_trailing_slashes(std::move(state_dir));
  impl_->local_fingerprint = std::move(local_fingerprint);
}

KnownPeersStore::~KnownPeersStore() = default;
KnownPeersStore::KnownPeersStore(KnownPeersStore &&) noexcept = default;
KnownPeersStore &
KnownPeersStore::operator=(KnownPeersStore &&) noexcept = default;

KnownPeersStore KnownPeersStore::open(const std::string &state_dir,
                                      const std::string &local_fingerprint) {
  KnownPeersStore store(state_dir, local_fingerprint);
  store.load();
  return store;
}

std::string KnownPeersStore::path() const { return impl_->file_path().string(); }

void KnownPeersStore::load() {
  std::lock_guard<std::mutex> lock(impl_->mu);
  impl_->peers.clear();
  impl_->invites.clear();

  auto raw = read_regular_file(impl_->file_path(), /*require_private_mode=*/false);
  if (!raw)
    return;

  json root;
  try {
    root = json::parse(*raw);
  } catch (const std::exception &e) {
    throw Problem(ErrorCode::Invalid,
                  std::string("failed to parse known_peers.json: ") + e.what());
  }
  if (!root.is_object())
    throw Problem(ErrorCode::Invalid, "known_peers.json root must be object");
  int schema = root.value("schema_version", 0);
  if (schema != 1)
    throw Problem(ErrorCode::Version,
                  "unsupported known_peers.json schema_version");

  if (root.contains("peers")) {
    if (!root["peers"].is_array())
      throw Problem(ErrorCode::Invalid, "known_peers.json peers must be array");
    for (const auto &jp : root["peers"]) {
      PeerPinRecord rec;
      rec.peer_id = jp.at("peer_id").get<std::string>();
      rec.label = jp.value("label", std::string{});
      rec.pubkey_pem = jp.at("pubkey_pem").get<std::string>();
      rec.fingerprint = jp.at("fingerprint").get<std::string>();
      if (jp.contains("endpoints") && jp["endpoints"].is_array())
        rec.endpoints = jp["endpoints"].get<std::vector<std::string>>();
      rec.allowed_scopes = jp.value("allowed_scopes", uint64_t{0});
      rec.paired_at_ms = jp.value("paired_at_ms", uint64_t{0});
      rec.revoked_at_ms = jp.value("revoked_at_ms", uint64_t{0});

      // Verify stored fingerprint matches Ed25519 SPKI of pubkey_pem.
      std::string computed_fp = spki_fingerprint_from_pubkey_pem(rec.pubkey_pem);
      if (computed_fp != rec.fingerprint)
        throw Problem(ErrorCode::Invalid,
                      "peer record fingerprint mismatch for " + rec.peer_id);
      impl_->peers.push_back(std::move(rec));
    }
  }

  if (root.contains("invites")) {
    if (!root["invites"].is_array())
      throw Problem(ErrorCode::Invalid,
                    "known_peers.json invites must be array");
    for (const auto &ji : root["invites"]) {
      MeshInvite inv;
      inv.invite_id = ji.at("invite_id").get<std::string>();
      inv.label = ji.value("label", std::string{});
      inv.secret_sha256 = ji.at("secret_sha256").get<std::string>();
      inv.scopes = ji.value("scopes", uint64_t{0});
      inv.created_at_ms = ji.value("created_at_ms", uint64_t{0});
      inv.expires_at_ms = ji.value("expires_at_ms", uint64_t{0});
      inv.consumed = ji.value("consumed", false);
      inv.consumed_at_ms = ji.value("consumed_at_ms", uint64_t{0});
      inv.consumed_by_fingerprint =
          ji.value("consumed_by_fingerprint", std::string{});
      impl_->invites.push_back(std::move(inv));
    }
  }
}

void KnownPeersStore::save() const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  impl_->save_locked();
}

CreatedInvite KnownPeersStore::create_invite(const std::string &label,
                                             uint64_t scopes, uint64_t ttl_ms,
                                             uint64_t now_ms) {
  if (ttl_ms == 0)
    throw Problem(ErrorCode::Invalid, "invite ttl_ms must be positive");

  std::lock_guard<std::mutex> lock(impl_->mu);
  std::string invite_id = "inv_" + crypto::random_hex(12);
  std::string one_time_secret = crypto::random_hex(32); // 256 bits
  std::string secret_hash = crypto::sha256_hex(one_time_secret);

  uint64_t expires_at_ms =
      (now_ms > UINT64_MAX - ttl_ms) ? UINT64_MAX : (now_ms + ttl_ms);

  MeshInvite inv;
  inv.invite_id = invite_id;
  inv.label = label;
  inv.secret_sha256 = secret_hash;
  inv.scopes = scopes;
  inv.created_at_ms = now_ms;
  inv.expires_at_ms = expires_at_ms;
  inv.consumed = false;

  impl_->invites.push_back(std::move(inv));
  try {
    impl_->save_locked();
  } catch (...) {
    impl_->invites.pop_back();
    throw;
  }

  CreatedInvite out;
  out.invite_id = invite_id;
  out.one_time_secret_hex = std::move(one_time_secret);
  out.inviter_fingerprint = impl_->local_fingerprint;
  out.short_code = derive_short_code(impl_->local_fingerprint, invite_id,
                                     secret_hash);
  out.expires_at_ms = expires_at_ms;
  return out;
}

PeerPinRecord KnownPeersStore::consume_invite(
    const std::string &invite_id, std::string_view secret_hex,
    const std::string &joiner_pubkey_pem, const std::string &joiner_label,
    const std::vector<std::string> &joiner_endpoints, uint64_t now_ms) {
  std::lock_guard<std::mutex> lock(impl_->mu);

  auto it = std::find_if(
      impl_->invites.begin(), impl_->invites.end(),
      [&](const MeshInvite &inv) { return inv.invite_id == invite_id; });
  if (it == impl_->invites.end())
    throw Problem(ErrorCode::Missing, "invite not found");
  if (it->consumed)
    throw Problem(ErrorCode::Invalid, "invite already consumed");
  if (now_ms >= it->expires_at_ms)
    throw Problem(ErrorCode::Invalid, "invite expired");

  std::string provided_hash = crypto::sha256_hex(secret_hex);
  if (!crypto::constant_time_equal(provided_hash, it->secret_sha256))
    throw Problem(ErrorCode::Invalid, "invalid invite secret");

  // Validate joiner's Ed25519 public key before mutating state.
  std::string fp = spki_fingerprint_from_pubkey_pem(joiner_pubkey_pem);

  // Snapshot state so a failed atomic save leaves in-memory state unchanged.
  MeshInvite saved_invite = *it;
  auto saved_peers = impl_->peers;

  it->consumed = true;
  it->consumed_at_ms = now_ms;
  it->consumed_by_fingerprint = fp;

  PeerPinRecord rec;
  auto pit = std::find_if(
      impl_->peers.begin(), impl_->peers.end(),
      [&](const PeerPinRecord &p) { return p.fingerprint == fp; });
  if (pit != impl_->peers.end()) {
    pit->label = joiner_label.empty() ? it->label : joiner_label;
    pit->pubkey_pem = joiner_pubkey_pem;
    pit->endpoints = joiner_endpoints;
    pit->allowed_scopes = it->scopes;
    pit->paired_at_ms = now_ms;
    pit->revoked_at_ms = 0;
    rec = *pit;
  } else {
    rec.peer_id = "peer-" + short_fingerprint(fp);
    rec.label = joiner_label.empty() ? it->label : joiner_label;
    rec.pubkey_pem = joiner_pubkey_pem;
    rec.fingerprint = fp;
    rec.endpoints = joiner_endpoints;
    rec.allowed_scopes = it->scopes;
    rec.paired_at_ms = now_ms;
    rec.revoked_at_ms = 0;
    impl_->peers.push_back(rec);
  }

  try {
    impl_->save_locked();
  } catch (...) {
    *it = std::move(saved_invite);
    impl_->peers = std::move(saved_peers);
    throw;
  }
  return rec;
}

PeerPinRecord KnownPeersStore::pin_peer(
    const std::string &label, const std::string &pubkey_pem,
    const std::vector<std::string> &endpoints, uint64_t allowed_scopes,
    uint64_t now_ms, const std::string &peer_id_override) {
  std::string fp = spki_fingerprint_from_pubkey_pem(pubkey_pem);

  std::lock_guard<std::mutex> lock(impl_->mu);
  auto saved_peers = impl_->peers;

  PeerPinRecord rec;
  auto pit = std::find_if(
      impl_->peers.begin(), impl_->peers.end(),
      [&](const PeerPinRecord &p) { return p.fingerprint == fp; });
  if (pit != impl_->peers.end()) {
    if (!peer_id_override.empty())
      pit->peer_id = peer_id_override;
    pit->label = label;
    pit->pubkey_pem = pubkey_pem;
    pit->endpoints = endpoints;
    pit->allowed_scopes = allowed_scopes;
    pit->paired_at_ms = now_ms;
    pit->revoked_at_ms = 0;
    rec = *pit;
  } else {
    rec.peer_id = peer_id_override.empty() ? ("peer-" + short_fingerprint(fp))
                                           : peer_id_override;
    rec.label = label;
    rec.pubkey_pem = pubkey_pem;
    rec.fingerprint = fp;
    rec.endpoints = endpoints;
    rec.allowed_scopes = allowed_scopes;
    rec.paired_at_ms = now_ms;
    rec.revoked_at_ms = 0;
    impl_->peers.push_back(rec);
  }

  try {
    impl_->save_locked();
  } catch (...) {
    impl_->peers = std::move(saved_peers);
    throw;
  }
  return rec;
}

bool KnownPeersStore::revoke_peer(std::string_view peer_id_or_fp,
                                  uint64_t now_ms) {
  if (peer_id_or_fp.empty())
    return false;
  std::lock_guard<std::mutex> lock(impl_->mu);

  PeerPinRecord *match = nullptr;
  // Exact match on peer_id or full fingerprint first.
  for (auto &p : impl_->peers) {
    if (p.peer_id == peer_id_or_fp || p.fingerprint == peer_id_or_fp) {
      match = &p;
      break;
    }
  }
  // Fallback: unambiguous prefix match on fingerprint (at least 8 hex chars).
  if (!match && peer_id_or_fp.size() >= 8) {
    size_t count = 0;
    for (auto &p : impl_->peers) {
      if (p.fingerprint.starts_with(peer_id_or_fp)) {
        match = &p;
        ++count;
      }
    }
    if (count != 1)
      match = nullptr;
  }
  if (!match)
    return false;

  uint64_t prev_revoked = match->revoked_at_ms;
  match->revoked_at_ms = (now_ms == 0 ? 1 : now_ms);
  try {
    impl_->save_locked();
  } catch (...) {
    match->revoked_at_ms = prev_revoked;
    throw;
  }
  return true;
}

std::vector<PeerPinRecord>
KnownPeersStore::list_peers(bool include_revoked) const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (include_revoked)
    return impl_->peers;
  std::vector<PeerPinRecord> out;
  for (const auto &p : impl_->peers) {
    if (p.is_active())
      out.push_back(p);
  }
  return out;
}

std::vector<MeshInvite>
KnownPeersStore::list_invites(bool include_consumed) const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (include_consumed)
    return impl_->invites;
  std::vector<MeshInvite> out;
  for (const auto &inv : impl_->invites) {
    if (!inv.consumed)
      out.push_back(inv);
  }
  return out;
}

std::optional<PeerPinRecord>
KnownPeersStore::find_active_peer_by_fingerprint(std::string_view fp) const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  for (const auto &p : impl_->peers) {
    if (p.fingerprint == fp && p.is_active())
      return p;
  }
  return std::nullopt;
}

std::optional<PeerPinRecord>
KnownPeersStore::find_peer(std::string_view peer_id_or_fp) const {
  if (peer_id_or_fp.empty())
    return std::nullopt;
  std::lock_guard<std::mutex> lock(impl_->mu);
  for (const auto &p : impl_->peers) {
    if (p.peer_id == peer_id_or_fp || p.fingerprint == peer_id_or_fp)
      return p;
  }
  if (peer_id_or_fp.size() >= 8) {
    const PeerPinRecord *match = nullptr;
    size_t count = 0;
    for (const auto &p : impl_->peers) {
      if (p.fingerprint.starts_with(peer_id_or_fp)) {
        match = &p;
        ++count;
      }
    }
    if (count == 1 && match)
      return *match;
  }
  return std::nullopt;
}

// ---------------------------------------------------------------------------
// MeshTlsContext & TlsChannel (Mutual TLS 1.3 with Ed25519 Peer Pinning)
// ---------------------------------------------------------------------------

struct MeshTlsContext::Impl {
  SslCtxPtr ctx;
  PeerVerifier verifier;
  bool is_server{false};
  bool require_peer_cert{true};

  static int verify_peer_cert_cb(X509_STORE_CTX *store_ctx, void *arg) {
    auto *self = static_cast<Impl *>(arg);
    if (!self || !self->verifier || !store_ctx) {
      if (store_ctx)
        X509_STORE_CTX_set_error(store_ctx, X509_V_ERR_APPLICATION_VERIFICATION);
      return 0;
    }

    X509 *cert = X509_STORE_CTX_get0_cert(store_ctx);
    if (!cert) {
      X509_STORE_CTX_set_error(store_ctx, X509_V_ERR_APPLICATION_VERIFICATION);
      return 0;
    }

    EVP_PKEY *pkey = X509_get0_pubkey(cert);
    if (!pkey || EVP_PKEY_get_base_id(pkey) != EVP_PKEY_ED25519) {
      X509_STORE_CTX_set_error(store_ctx, X509_V_ERR_APPLICATION_VERIFICATION);
      return 0;
    }

    try {
      std::string fp = spki_fingerprint_from_pkey(pkey);
      std::string pub_pem = pkey_to_public_pem(pkey);
      if (self->verifier(fp, pub_pem)) {
        X509_STORE_CTX_set_error(store_ctx, X509_V_OK);
        return 1;
      }
    } catch (...) {
      X509_STORE_CTX_set_error(store_ctx, X509_V_ERR_APPLICATION_VERIFICATION);
      return 0;
    }

    X509_STORE_CTX_set_error(store_ctx, X509_V_ERR_APPLICATION_VERIFICATION);
    return 0;
  }

  static std::shared_ptr<Impl> create(const HostIdentity *identity,
                                      PeerVerifier peer_verifier,
                                      bool server_mode,
                                      bool require_peer_cert = true,
                                      const std::string &cert_path = {},
                                      const std::string &key_path = {}) {
    if (require_peer_cert && !peer_verifier)
      throw Problem(ErrorCode::Invalid,
                    "MeshTlsContext requires a non-empty peer verifier");

    ERR_clear_error();
    auto impl = std::make_shared<Impl>();
    impl->is_server = server_mode;
    impl->require_peer_cert = require_peer_cert;
    impl->verifier = std::move(peer_verifier);
    impl->ctx.reset(SSL_CTX_new(TLS_method()));
    if (!impl->ctx)
      throw Problem(ErrorCode::Io,
                    "SSL_CTX_new failed: " + drain_openssl_errors());

    SSL_CTX *ctx = impl->ctx.get();

    // Strictly TLS 1.3 only, zero replayable 0-RTT early data, and no session
    // tickets/resumption cache so revocations take effect immediately on every
    // new handshake.
    if (SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION) != 1 ||
        SSL_CTX_set_max_proto_version(ctx, TLS1_3_VERSION) != 1)
      throw Problem(ErrorCode::Io,
                    "failed to enforce TLS 1.3: " + drain_openssl_errors());
    if (SSL_CTX_set_max_early_data(ctx, 0) != 1)
      throw Problem(ErrorCode::Io,
                    "failed to disable TLS 1.3 early data: " +
                        drain_openssl_errors());
    if (SSL_CTX_set_num_tickets(ctx, 0) != 1)
      throw Problem(ErrorCode::Io,
                    "failed to disable TLS 1.3 session tickets: " +
                        drain_openssl_errors());
    SSL_CTX_set_options(ctx, SSL_OP_NO_TICKET);
    SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_OFF);

    EvpPkeyPtr pkey;
    if (identity) {
      auto cert = parse_x509_pem(identity->cert_pem);
      pkey = parse_private_key_pem(identity->private_key_pem);
      if (SSL_CTX_use_certificate(ctx, cert.get()) != 1)
        throw Problem(ErrorCode::Invalid,
                      "SSL_CTX_use_certificate failed: " + drain_openssl_errors());
    } else {
      if (require_peer_cert || !server_mode || cert_path.empty() || key_path.empty())
        throw Problem(ErrorCode::Invalid, "WSS needs a certificate and private key");
      auto pem = read_regular_file(key_path, /*require_private_mode=*/true, 64 * 1024);
      if (!pem)
        throw Problem(ErrorCode::Invalid, "WSS private key is missing");
      pkey = parse_private_key_pem(*pem, /*require_ed25519=*/false);
      struct stat cert_stat {};
      if (stat(cert_path.c_str(), &cert_stat) < 0 || !S_ISREG(cert_stat.st_mode))
        throw Problem(ErrorCode::Invalid, "expected WSS certificate file");
      SSL_CTX_set_default_passwd_cb(ctx, &no_password_cb);
      if (SSL_CTX_use_certificate_chain_file(ctx, cert_path.c_str()) != 1)
        throw Problem(ErrorCode::Invalid,
                      "WSS certificate chain: " + drain_openssl_errors());
      const auto *leaf = SSL_CTX_get0_certificate(ctx);
      const auto now = std::time(nullptr);
      const int start = leaf ? ASN1_TIME_cmp_time_t(X509_get0_notBefore(leaf), now) : -2;
      if ((start != -1 && start != 0) ||
          ASN1_TIME_cmp_time_t(X509_get0_notAfter(leaf), now) != 1)
        throw Problem(ErrorCode::Invalid, "WSS certificate is not currently valid");
    }
    if (SSL_CTX_use_PrivateKey(ctx, pkey.get()) != 1)
      throw Problem(ErrorCode::Invalid,
                    "SSL_CTX_use_PrivateKey failed: " + drain_openssl_errors());
    if (SSL_CTX_check_private_key(ctx) != 1)
      throw Problem(ErrorCode::Invalid,
                    "host certificate does not match private key: " +
                        drain_openssl_errors());

    if (require_peer_cert) {
      // Require mutual certificate authentication and route all peer verification
      // through our Ed25519 SPKI fingerprint callback.
      SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT,
                         nullptr);
      SSL_CTX_set_cert_verify_callback(ctx, &Impl::verify_peer_cert_cb,
                                       impl.get());
    } else {
      SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, nullptr);
    }
    return impl;
  }
};

struct TlsChannel::Impl {
  std::shared_ptr<MeshTlsContext::Impl> ctx_impl;
  SslPtr ssl;
  int fd{-1};
  bool is_server{false};
  bool handshake_done{false};
  bool want_read{false};
  bool want_write{false};
  std::string peer_fingerprint;
  std::string peer_pubkey_pem;
  std::string last_error;

  TlsStepResult handle_ssl_error(int rc, const char *op_name) {
    int err = SSL_get_error(ssl.get(), rc);
    if (err == SSL_ERROR_WANT_READ) {
      want_read = true;
      want_write = false;
      return TlsStepResult::WantRead;
    }
    if (err == SSL_ERROR_WANT_WRITE) {
      want_write = true;
      want_read = false;
      return TlsStepResult::WantWrite;
    }
    want_read = false;
    want_write = false;
    if (err == SSL_ERROR_ZERO_RETURN)
      return TlsStepResult::Closed;
    std::string detail = drain_openssl_errors();
    if (err == SSL_ERROR_SYSCALL && detail.empty()) {
      if (errno != 0)
        detail = strerror(errno);
      else
        detail = "unexpected EOF";
    }
    last_error = std::string(op_name) + " failed (ssl_err=" +
                 std::to_string(err) +
                 (detail.empty() ? ")" : ("): " + detail));
    return TlsStepResult::Error;
  }
};

std::optional<WebSocketIdentity> installed_websocket_identity(
    const std::string &config_dir) {
  auto dir = fs::path(config_dir) / "wss";
  struct stat st {};
  if (lstat(dir.c_str(), &st) < 0) {
    if (errno == ENOENT)
      return std::nullopt;
    throw Problem(ErrorCode::Io, "cannot inspect WSS service directory");
  }
  if (!S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0077))
    throw Problem(ErrorCode::Invalid, "expected private user-owned WSS directory");
  return WebSocketIdentity{(dir / "chain.pem").string(),
                           (dir / "key.pem").string()};
}

MeshTlsContext::MeshTlsContext() = default;
MeshTlsContext::~MeshTlsContext() = default;
MeshTlsContext::MeshTlsContext(std::shared_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

MeshTlsContext MeshTlsContext::make_server(const HostIdentity &identity,
                                           PeerVerifier verifier) {
  return MeshTlsContext(
      Impl::create(&identity, std::move(verifier), /*server_mode=*/true,
                   /*require_peer_cert=*/true));
}

MeshTlsContext MeshTlsContext::make_tls_server(const HostIdentity &identity) {
  return MeshTlsContext(
      Impl::create(&identity, PeerVerifier{}, /*server_mode=*/true,
                   /*require_peer_cert=*/false));
}

MeshTlsContext MeshTlsContext::make_tls_server_files(const std::string &cert_path,
                                                       const std::string &key_path) {
  return MeshTlsContext(Impl::create(nullptr, PeerVerifier{}, true, false,
                                      cert_path, key_path));
}

MeshTlsContext MeshTlsContext::make_client(const HostIdentity &identity,
                                           PeerVerifier verifier) {
  return MeshTlsContext(
      Impl::create(&identity, std::move(verifier), /*server_mode=*/false,
                   /*require_peer_cert=*/true));
}

bool MeshTlsContext::valid() const { return impl_ && impl_->ctx != nullptr; }
bool MeshTlsContext::is_server() const { return impl_ && impl_->is_server; }

TlsChannel MeshTlsContext::accept(int fd) const {
  if (!valid() || !impl_->is_server)
    throw Problem(ErrorCode::Invalid,
                  "accept() requires a valid server MeshTlsContext");
  if (fd < 0)
    throw Problem(ErrorCode::Invalid, "invalid socket fd for TLS accept");

  ERR_clear_error();
  auto ch = std::make_unique<TlsChannel::Impl>();
  ch->ctx_impl = impl_;
  ch->fd = fd;
  ch->is_server = true;
  ch->ssl.reset(SSL_new(impl_->ctx.get()));
  if (!ch->ssl)
    throw Problem(ErrorCode::Io, "SSL_new failed: " + drain_openssl_errors());
  SSL_set_mode(ch->ssl.get(),
               SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
  if (SSL_set_fd(ch->ssl.get(), fd) != 1)
    throw Problem(ErrorCode::Io, "SSL_set_fd failed: " + drain_openssl_errors());
  SSL_set_accept_state(ch->ssl.get());
  return TlsChannel(std::move(ch));
}

TlsChannel MeshTlsContext::connect(int fd) const {
  if (!valid() || impl_->is_server)
    throw Problem(ErrorCode::Invalid,
                  "connect() requires a valid client MeshTlsContext");
  if (fd < 0)
    throw Problem(ErrorCode::Invalid, "invalid socket fd for TLS connect");

  ERR_clear_error();
  auto ch = std::make_unique<TlsChannel::Impl>();
  ch->ctx_impl = impl_;
  ch->fd = fd;
  ch->is_server = false;
  ch->ssl.reset(SSL_new(impl_->ctx.get()));
  if (!ch->ssl)
    throw Problem(ErrorCode::Io, "SSL_new failed: " + drain_openssl_errors());
  SSL_set_mode(ch->ssl.get(),
               SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
  if (SSL_set_fd(ch->ssl.get(), fd) != 1)
    throw Problem(ErrorCode::Io, "SSL_set_fd failed: " + drain_openssl_errors());
  SSL_set_connect_state(ch->ssl.get());
  return TlsChannel(std::move(ch));
}

TlsChannel::TlsChannel() = default;
TlsChannel::~TlsChannel() = default;
TlsChannel::TlsChannel(TlsChannel &&) noexcept = default;
TlsChannel &TlsChannel::operator=(TlsChannel &&) noexcept = default;
TlsChannel::TlsChannel(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

bool TlsChannel::valid() const { return impl_ && impl_->ssl != nullptr; }
bool TlsChannel::handshake_done() const { return impl_ && impl_->handshake_done; }
bool TlsChannel::want_read() const { return impl_ && impl_->want_read; }
bool TlsChannel::want_write() const { return impl_ && impl_->want_write; }
int TlsChannel::fd() const { return impl_ ? impl_->fd : -1; }

bool TlsChannel::has_pending_read() const {
  return valid() && impl_->handshake_done && SSL_pending(impl_->ssl.get()) > 0;
}

const std::string &TlsChannel::peer_fingerprint() const {
  static const std::string kEmpty;
  return impl_ ? impl_->peer_fingerprint : kEmpty;
}

const std::string &TlsChannel::peer_pubkey_pem() const {
  static const std::string kEmpty;
  return impl_ ? impl_->peer_pubkey_pem : kEmpty;
}

const std::string &TlsChannel::last_error() const {
  static const std::string kEmpty;
  return impl_ ? impl_->last_error : kEmpty;
}

std::string TlsChannel::protocol_version() const {
  if (!valid())
    return {};
  const char *v = SSL_get_version(impl_->ssl.get());
  return v ? std::string(v) : std::string{};
}

std::string TlsChannel::cipher_name() const {
  if (!valid())
    return {};
  const char *c = SSL_get_cipher_name(impl_->ssl.get());
  return c ? std::string(c) : std::string{};
}

TlsStepResult TlsChannel::handshake_step() {
  if (!valid())
    return TlsStepResult::Error;
  if (impl_->handshake_done)
    return TlsStepResult::Ok;

  ERR_clear_error();
  int rc = SSL_do_handshake(impl_->ssl.get());
  if (rc == 1) {
    impl_->want_read = false;
    impl_->want_write = false;

    if (SSL_version(impl_->ssl.get()) != TLS1_3_VERSION) {
      impl_->last_error = "negotiated protocol is not TLS 1.3";
      return TlsStepResult::Error;
    }
    if (impl_->ctx_impl->require_peer_cert) {
      if (SSL_get_verify_result(impl_->ssl.get()) != X509_V_OK) {
        impl_->last_error = "peer certificate verification did not succeed";
        return TlsStepResult::Error;
      }
      X509Ptr peer_cert(SSL_get1_peer_certificate(impl_->ssl.get()));
      if (!peer_cert) {
        impl_->last_error = "peer did not present a certificate";
        return TlsStepResult::Error;
      }
      EVP_PKEY *peer_pkey = X509_get0_pubkey(peer_cert.get());
      if (!peer_pkey || EVP_PKEY_get_base_id(peer_pkey) != EVP_PKEY_ED25519) {
        impl_->last_error = "peer certificate key is not Ed25519";
        return TlsStepResult::Error;
      }
      try {
        impl_->peer_fingerprint = spki_fingerprint_from_pkey(peer_pkey);
        impl_->peer_pubkey_pem = pkey_to_public_pem(peer_pkey);
      } catch (const std::exception &e) {
        impl_->last_error = e.what();
        return TlsStepResult::Error;
      }
    }
    impl_->handshake_done = true;
    return TlsStepResult::Ok;
  }

  return impl_->handle_ssl_error(rc, "SSL_do_handshake");
}

TlsIoResult TlsChannel::read(std::span<uint8_t> buf) {
  TlsIoResult res;
  if (!valid() || !impl_->handshake_done) {
    res.status = TlsStepResult::Error;
    res.error = "TLS read attempted before handshake completion";
    return res;
  }
  if (buf.empty()) {
    res.status = TlsStepResult::Ok;
    res.bytes = 0;
    return res;
  }

  ERR_clear_error();
  int chunk = static_cast<int>(
      std::min<size_t>(buf.size(), static_cast<size_t>(INT_MAX)));
  int rc = SSL_read(impl_->ssl.get(), buf.data(), chunk);
  if (rc > 0) {
    impl_->want_read = false;
    impl_->want_write = false;
    res.status = TlsStepResult::Ok;
    res.bytes = static_cast<size_t>(rc);
    return res;
  }
  res.status = impl_->handle_ssl_error(rc, "SSL_read");
  res.error = impl_->last_error;
  return res;
}

TlsIoResult TlsChannel::write(std::span<const uint8_t> buf) {
  TlsIoResult res;
  if (!valid() || !impl_->handshake_done) {
    res.status = TlsStepResult::Error;
    res.error = "TLS write attempted before handshake completion";
    return res;
  }
  if (buf.empty()) {
    res.status = TlsStepResult::Ok;
    res.bytes = 0;
    return res;
  }

  ERR_clear_error();
  int chunk = static_cast<int>(
      std::min<size_t>(buf.size(), static_cast<size_t>(INT_MAX)));
  int rc = SSL_write(impl_->ssl.get(), buf.data(), chunk);
  if (rc > 0) {
    impl_->want_read = false;
    impl_->want_write = false;
    res.status = TlsStepResult::Ok;
    res.bytes = static_cast<size_t>(rc);
    return res;
  }
  res.status = impl_->handle_ssl_error(rc, "SSL_write");
  res.error = impl_->last_error;
  return res;
}

TlsStepResult TlsChannel::shutdown() {
  if (!valid())
    return TlsStepResult::Closed;
  ERR_clear_error();
  int rc = SSL_shutdown(impl_->ssl.get());
  if (rc == 1) {
    impl_->want_read = false;
    impl_->want_write = false;
    return TlsStepResult::Ok;
  }
  if (rc == 0) {
    // close_notify sent; peer close_notify may still be pending.
    return TlsStepResult::WantRead;
  }
  return impl_->handle_ssl_error(rc, "SSL_shutdown");
}

} // namespace side2
