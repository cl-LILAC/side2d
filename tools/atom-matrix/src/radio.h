#pragma once

#include "matrix.h"
namespace radio {
void begin();
bool usbCommand(const char *line, size_t length);
bool receive(matrix::Snapshot &snapshot);
void acknowledge(const char *line);
} // namespace radio
