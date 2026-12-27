#pragma once

#include <cstddef>
#include <cstdint>

class Epub;

namespace bookTextStats {
struct RemainingStats {
  uint32_t wordsLeft = 0;
  uint32_t sentencesLeft = 0;
  uint32_t pagesLeft = 0;
  uint32_t chaptersLeft = 0;
  int percent = 0;
  bool valid = false;
};

RemainingStats computeRemaining(const Epub& epub);
void formatWithCommas(uint32_t value, char* buf, size_t bufSize);
}  // namespace bookTextStats
