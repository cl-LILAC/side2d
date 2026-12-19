#pragma once
#include "shared/protocol.hpp"
#include <stop_token>

namespace side2 {
constexpr size_t max_upload_bytes = 2 * 1024 * 1024;

// IPC carries a general error category and a message. Keep the upload
// diagnostics stable so the hub can emit specific v2 error codes.
inline constexpr char image_storage_full[] = "temporary image storage is full";
inline constexpr char image_peer_unsupported[] =
    "peer lacks image upload support";

// Called only by the owning daemon's file worker. No client-supplied path.
ImageUploaded store_image_upload(const std::string &state_dir,
                                 const ImageUpload &request,
                                 std::stop_token cancel);
} // namespace side2
