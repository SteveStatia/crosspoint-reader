#pragma once

#include <cstdint>

enum class ReaderLaunchReason : uint8_t {
  UserOpen,
  WakeResume,
  InternalReload,
};
