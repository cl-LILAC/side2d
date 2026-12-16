#pragma once

#include "shared/protocol.hpp"
#include <string>
#include <string_view>

namespace side2 {

std::string sniff_image_mime(std::string_view bytes);
ImageData fetch_image(const ImageFetch &req);

} // namespace side2
