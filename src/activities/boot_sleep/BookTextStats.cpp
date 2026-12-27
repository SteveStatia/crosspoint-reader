#include "BookTextStats.h"

#include <Epub.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Print.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "activities/reader/ProgressFile.h"

namespace bookTextStats {
namespace {

constexpr uint32_t kCacheMagic = 0x54535431u;
constexpr uint32_t kCacheVersion = 1u;
constexpr size_t kStreamChunkSize = 1024;
constexpr float kDefaultWordsPerPage = 150.0f;

struct CacheHeader {
  uint32_t magic;
  uint32_t version;
  uint32_t spineCount;
};

struct SpineCounts {
  uint32_t words;
  uint32_t sentences;
};

static_assert(sizeof(CacheHeader) == 12);
static_assert(sizeof(SpineCounts) == 8);

bool isAsciiSpace(const uint8_t b) { return b == ' ' || b == '\t' || b == '\n' || b == '\r' || b == '\f' || b == '\v'; }

char toLowerAscii(const uint8_t b) {
  return (b >= 'A' && b <= 'Z') ? static_cast<char>(b + ('a' - 'A')) : static_cast<char>(b);
}

bool isAsciiWordChar(const uint8_t b) {
  return (b >= '0' && b <= '9') || (b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z');
}

bool isEntityChar(const uint8_t b) {
  return (b >= '0' && b <= '9') || (b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z') || b == '#';
}

bool isWordConnector(const uint32_t cp) { return cp == '\'' || cp == '-' || cp == 0x2019u; }

bool isUnicodePunctOrSpace(const uint32_t cp) {
  return cp == 0x00A0u || cp == 0x00ABu || cp == 0x00BBu || (cp >= 0x2000u && cp <= 0x206Fu) ||
         (cp >= 0x3000u && cp <= 0x303Fu) || (cp >= 0xFF00u && cp <= 0xFF0Fu) || (cp >= 0xFF1Au && cp <= 0xFF20u);
}

bool isSentenceEnd(const uint32_t cp) {
  return cp == '.' || cp == '!' || cp == '?' || cp == 0x2026u || cp == 0x3002u || cp == 0xFF01u || cp == 0xFF1Fu;
}

class WordSentenceCounter final : public Print {
 public:
  size_t write(const uint8_t c) override { return write(&c, 1); }

  size_t write(const uint8_t* buf, const size_t size) override {
    if (!buf || size == 0) return 0;
    for (size_t i = 0; i < size; ++i) {
      processByte(buf[i]);
    }
    return size;
  }

  void finish() {
    if (words_ > 0 && sentences_ == 0) sentences_ = 1;
  }

  uint32_t words() const { return words_; }
  uint32_t sentences() const { return sentences_; }

 private:
  enum class ParseState : uint8_t { Text, Tag, Entity };
  enum class SkipTag : uint8_t { None, Head, Style, Script, Title };

  static SkipTag matchSkipTag(const char* name, const uint8_t len) {
    if (len == 4 && memcmp(name, "head", 4) == 0) return SkipTag::Head;
    if (len == 5 && memcmp(name, "style", 5) == 0) return SkipTag::Style;
    if (len == 6 && memcmp(name, "script", 6) == 0) return SkipTag::Script;
    if (len == 5 && memcmp(name, "title", 5) == 0) return SkipTag::Title;
    return SkipTag::None;
  }

  void resetTag() {
    tagClosing_ = false;
    tagNameStarted_ = false;
    tagNameDone_ = false;
    tagIgnore_ = false;
    tagQuote_ = 0;
    tagLastNonWs_ = 0;
    tagNameLen_ = 0;
  }

  void processByte(const uint8_t b) {
    if (state_ == ParseState::Tag) {
      if (tagQuote_ != 0) {
        if (b == tagQuote_) tagQuote_ = 0;
        return;
      }
      // Script/style bodies can contain raw '<'; resync tag matching for </script>|</style>.
      if ((skipTag_ == SkipTag::Script || skipTag_ == SkipTag::Style) && b == '<') {
        resetTag();
        return;
      }
      if (skipTag_ != SkipTag::Script && skipTag_ != SkipTag::Style && (b == '\'' || b == '"')) {
        tagQuote_ = b;
        tagLastNonWs_ = b;
        tagNameDone_ = true;
        return;
      }
      if (b == '>') {
        const SkipTag matched = matchSkipTag(tagName_, tagNameLen_);
        if (skipTag_ != SkipTag::None) {
          if (tagClosing_ && matched == skipTag_) skipTag_ = SkipTag::None;
        } else if (!tagClosing_ && tagLastNonWs_ != '/' && matched != SkipTag::None) {
          skipTag_ = matched;
        }
        state_ = ParseState::Text;
        return;
      }
      if (!tagNameStarted_) {
        if (isAsciiSpace(b)) return;
        tagNameStarted_ = true;
        if (b == '/') {
          tagClosing_ = true;
          return;
        }
        if (b == '!' || b == '?') {
          tagIgnore_ = true;
          tagNameDone_ = true;
          return;
        }
      }
      if (!tagIgnore_ && !tagNameDone_) {
        if (isAsciiSpace(b) || b == '/') {
          tagNameDone_ = true;
        } else if (tagNameLen_ < 12) {
          tagName_[tagNameLen_++] = toLowerAscii(b);
        }
      }
      if (!isAsciiSpace(b)) tagLastNonWs_ = b;
      return;
    }

    if (state_ == ParseState::Entity) {
      if (b == ';') {
        state_ = ParseState::Text;
        return;
      }
      if (isEntityChar(b) && entityLen_ < 12) {
        ++entityLen_;
        return;
      }
      state_ = ParseState::Text;
    }

    if (b == '<') {
      utf8Rem_ = 0;
      inWord_ = false;
      state_ = ParseState::Tag;
      resetTag();
      return;
    }
    if (skipTag_ != SkipTag::None) return;

    if (b == '&') {
      utf8Rem_ = 0;
      inWord_ = false;
      state_ = ParseState::Entity;
      entityLen_ = 0;
      return;
    }

    if (b < 0x80) {
      utf8Rem_ = 0;
      processCodepoint(b);
      return;
    }

    if (utf8Rem_ > 0 && (b & 0xC0u) == 0x80u) {
      utf8Cp_ = (utf8Cp_ << 6) | (b & 0x3Fu);
      if (--utf8Rem_ == 0) processCodepoint(utf8Cp_);
      return;
    }
    utf8Rem_ = 0;
    if ((b & 0xE0u) == 0xC0u) {
      utf8Cp_ = b & 0x1Fu;
      utf8Rem_ = 1;
    } else if ((b & 0xF0u) == 0xE0u) {
      utf8Cp_ = b & 0x0Fu;
      utf8Rem_ = 2;
    } else if ((b & 0xF8u) == 0xF0u) {
      utf8Cp_ = b & 0x07u;
      utf8Rem_ = 3;
    }
  }

  void processCodepoint(const uint32_t cp) {
    if (inWord_ && isWordConnector(cp)) return;
    if (cp < 0x80u ? isAsciiWordChar(static_cast<uint8_t>(cp)) : !isUnicodePunctOrSpace(cp)) {
      if (!inWord_) {
        inWord_ = true;
        ++words_;
        hasWordInSentence_ = true;
      }
      return;
    }

    inWord_ = false;
    if (isSentenceEnd(cp) && hasWordInSentence_) {
      ++sentences_;
      hasWordInSentence_ = false;
    }
  }

  ParseState state_ = ParseState::Text;
  SkipTag skipTag_ = SkipTag::None;
  bool inWord_ = false;
  bool hasWordInSentence_ = false;
  bool tagClosing_ = false;
  bool tagNameStarted_ = false;
  bool tagNameDone_ = false;
  bool tagIgnore_ = false;
  uint8_t tagQuote_ = 0;
  uint8_t tagLastNonWs_ = 0;
  char tagName_[12] = {};
  uint8_t tagNameLen_ = 0;
  uint8_t entityLen_ = 0;
  uint8_t utf8Rem_ = 0;
  uint32_t utf8Cp_ = 0;
  uint32_t words_ = 0;
  uint32_t sentences_ = 0;
};

bool loadCachedCounts(const std::string& cachePath, const int spineCount, std::vector<SpineCounts>& counts) {
  HalFile file;
  if (!Storage.openFileForRead("BTS", cachePath + "/text_stats.bin", file)) return false;

  CacheHeader header{};
  if (file.read(&header, sizeof(header)) != static_cast<int>(sizeof(header))) return false;
  if (header.magic != kCacheMagic || header.version != kCacheVersion ||
      header.spineCount != static_cast<uint32_t>(spineCount)) {
    return false;
  }

  counts.resize(static_cast<size_t>(spineCount));
  const size_t payloadBytes = static_cast<size_t>(spineCount) * sizeof(SpineCounts);
  if (file.read(counts.data(), payloadBytes) != static_cast<int>(payloadBytes)) {
    counts.clear();
    return false;
  }
  return true;
}

void saveCachedCounts(const std::string& cachePath, const std::vector<SpineCounts>& counts) {
  const std::string finalPath = cachePath + "/text_stats.bin";
  const std::string tmpPath = cachePath + "/text_stats.bin.tmp";

  {
    HalFile file;
    if (!Storage.openFileForWrite("BTS", tmpPath, file)) {
      LOG_ERR("BTS", "Could not open temp text stats file: %s", tmpPath.c_str());
      return;
    }

    const CacheHeader header{kCacheMagic, kCacheVersion, static_cast<uint32_t>(counts.size())};
    const size_t payloadBytes = counts.size() * sizeof(SpineCounts);
    if (file.write(reinterpret_cast<const uint8_t*>(&header), sizeof(header)) != sizeof(header) ||
        file.write(reinterpret_cast<const uint8_t*>(counts.data()), payloadBytes) != payloadBytes) {
      LOG_ERR("BTS", "Short write saving text stats to %s", tmpPath.c_str());
      return;
    }
    file.flush();
  }

  Storage.remove(finalPath.c_str());
  if (!Storage.rename(tmpPath.c_str(), finalPath.c_str())) {
    LOG_ERR("BTS", "Failed to rename text stats into place: %s", finalPath.c_str());
    Storage.remove(tmpPath.c_str());
  }
}

}  // namespace

RemainingStats computeRemaining(const Epub& epub) {
  RemainingStats stats;
  const int spineCount = epub.getSpineItemsCount();
  if (spineCount <= 0) return stats;

  std::vector<SpineCounts> counts;
  if (!loadCachedCounts(epub.getCachePath(), spineCount, counts)) {
    counts.resize(static_cast<size_t>(spineCount));
    for (int i = 0; i < spineCount; ++i) {
      const auto entry = epub.getSpineItem(i);
      WordSentenceCounter counter;
      epub.readItemContentsToStream(entry.href, counter, kStreamChunkSize);
      counter.finish();
      counts[static_cast<size_t>(i)] = {counter.words(), counter.sentences()};
    }
    saveCachedCounts(epub.getCachePath(), counts);
  }

  ProgressFile::SavedProgress saved;
  const bool progressLoaded = ProgressFile::read(epub.getCachePath(), saved);
  const int curSpine =
      (progressLoaded && saved.spineIndex >= 0 && saved.spineIndex < spineCount) ? saved.spineIndex : 0;
  const float intra = (progressLoaded && saved.hasTotalPages && saved.totalPages > 1)
                          ? std::clamp(static_cast<float>(saved.pageNumber) / static_cast<float>(saved.totalPages - 1),
                                       0.0f, 1.0f)
                          : 0.0f;

  const auto& curCounts = counts[static_cast<size_t>(curSpine)];
  const uint32_t curWordsLeft =
      static_cast<uint32_t>(std::lround(static_cast<float>(curCounts.words) * (1.0f - intra)));
  const uint32_t curSentsLeft =
      static_cast<uint32_t>(std::lround(static_cast<float>(curCounts.sentences) * (1.0f - intra)));

  uint32_t futureWords = 0;
  uint32_t futureSentences = 0;
  for (int i = curSpine + 1; i < spineCount; ++i) {
    futureWords += counts[static_cast<size_t>(i)].words;
    futureSentences += counts[static_cast<size_t>(i)].sentences;
  }

  stats.wordsLeft = curWordsLeft + futureWords;
  stats.sentencesLeft = curSentsLeft + futureSentences;

  if (progressLoaded && saved.hasTotalPages && saved.totalPages >= 2 && curCounts.words >= 150) {
    const float wordsPerPage =
        std::clamp(static_cast<float>(curCounts.words) / static_cast<float>(saved.totalPages), 60.0f, 500.0f);
    const int pageNum = std::max(0, saved.pageNumber);
    const uint32_t curPagesLeft =
        (saved.totalPages > pageNum + 1) ? static_cast<uint32_t>(saved.totalPages - 1 - pageNum) : 0u;
    stats.pagesLeft = curPagesLeft + static_cast<uint32_t>(std::lround(static_cast<float>(futureWords) / wordsPerPage));
  } else {
    stats.pagesLeft = static_cast<uint32_t>(std::lround(static_cast<float>(stats.wordsLeft) / kDefaultWordsPerPage));
  }

  const int tocCount = epub.getTocItemsCount();
  const int curToc = epub.getTocIndexForSpineIndex(curSpine);
  if (tocCount > 0 && curToc >= 0 && curToc < tocCount) {
    stats.chaptersLeft = static_cast<uint32_t>(tocCount - 1 - curToc);
  } else {
    uint32_t nonEmptyFuture = 0;
    for (int i = curSpine + 1; i < spineCount; ++i) {
      if (counts[static_cast<size_t>(i)].words > 0) ++nonEmptyFuture;
    }
    stats.chaptersLeft = nonEmptyFuture;
  }

  stats.percent = std::clamp(static_cast<int>(std::lround(epub.calculateProgress(curSpine, intra) * 100.0f)), 0, 100);
  stats.valid = true;
  return stats;
}

void formatWithCommas(uint32_t value, char* buf, const size_t bufSize) {
  if (!buf || bufSize == 0) return;
  char rev[16];
  size_t revLen = 0;
  uint8_t groupDigits = 0;
  do {
    if (groupDigits == 3) {
      rev[revLen++] = ',';
      groupDigits = 0;
    }
    rev[revLen++] = static_cast<char>('0' + (value % 10));
    value /= 10;
    ++groupDigits;
  } while (value > 0 && revLen < sizeof(rev));

  const size_t copyLen = std::min(revLen, bufSize - 1);
  for (size_t i = 0; i < copyLen; ++i) {
    buf[i] = rev[revLen - 1 - i];
  }
  buf[copyLen] = '\0';
}

}  // namespace bookTextStats
