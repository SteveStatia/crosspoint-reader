#include "LibraryShelfView.h"

#include <CoverToBmpConverter.h>
#include <Epub.h>
#include <Epub/BookMetadataCache.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <Txt.h>
#include <Xtc.h>
#include <ZipFile.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string_view>

#include "CrossPointState.h"
#include "activities/reader/ProgressFile.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/BookProgress.h"

namespace fui = freeink::ui;

namespace {

constexpr uint32_t kMetricsMagic = 0x53484D31u;
constexpr uint32_t kMetricsVersion = 1u;
constexpr char kMetricsPath[] = "/.crosspoint/shelf_metrics.bin";
constexpr char kMetricsTmpPath[] = "/.crosspoint/shelf_metrics.bin.tmp";
constexpr size_t kMaxMetricsEntries = 1024;

struct MetricsHeader {
  uint32_t magic;
  uint32_t version;
  uint32_t count;
};

static_assert(sizeof(MetricsHeader) == 12);

uint64_t fnv1a64(std::string_view text) {
  uint64_t hash = 14695981039346656037ULL;
  for (const char c : text) {
    hash ^= static_cast<uint8_t>(c);
    hash *= 1099511628211ULL;
  }
  return hash;
}

uint64_t fnv1a64Lower(std::string_view text) {
  uint64_t hash = 14695981039346656037ULL;
  for (const char c : text) {
    const uint8_t b = (c >= 'A' && c <= 'Z') ? static_cast<uint8_t>(c + ('a' - 'A')) : static_cast<uint8_t>(c);
    hash ^= b;
    hash *= 1099511628211ULL;
  }
  return hash;
}

bool endsWithIgnoreCase(std::string_view text, std::string_view suffix) {
  if (text.size() < suffix.size()) return false;
  const size_t offset = text.size() - suffix.size();
  for (size_t i = 0; i < suffix.size(); ++i) {
    char a = text[offset + i];
    char b = suffix[i];
    if (a >= 'A' && a <= 'Z') a = static_cast<char>(a + ('a' - 'A'));
    if (b >= 'A' && b <= 'Z') b = static_cast<char>(b + ('a' - 'A'));
    if (a != b) return false;
  }
  return true;
}

bool isHtmlContentEntry(std::string_view path) {
  return endsWithIgnoreCase(path, ".xhtml") || endsWithIgnoreCase(path, ".html") || endsWithIgnoreCase(path, ".htm");
}

struct OrientationGuard {
  GfxRenderer& renderer;
  GfxRenderer::Orientation saved;
  explicit OrientationGuard(GfxRenderer& r) : renderer(r), saved(r.getOrientation()) {}
  ~OrientationGuard() { renderer.setOrientation(saved); }
};

void drawDiamond(GfxRenderer& renderer, const int cx, const int cy, const int r, const bool black) {
  const int xs[4] = {cx, cx + r, cx, cx - r};
  const int ys[4] = {cy - r, cy, cy + r, cy};
  renderer.fillPolygon(xs, ys, 4, black);
}

}  // namespace

LibraryShelfView::LibraryShelfView(GfxRenderer& renderer) : renderer_(renderer), coverCache_(renderer) {}

void LibraryShelfView::begin() {
  if (!cacheBegun_) {
    coverCache_.begin();
    cacheBegun_ = true;
  }
  reset();
}

void LibraryShelfView::reset() {
  pageIndex_ = 0;
  pendingSyncEntry_ = -1;
  preparedPage_ = -1;
  preparedTotal_ = -1;
  coverSlots_.clear();
  spineSlots_.clear();
  spinePageStarts_.clear();
  spinePageStarts_.push_back(0);
  coverCache_.invalidate();
}

void LibraryShelfView::invalidateCovers() {
  preparedPage_ = -1;
  coverCache_.invalidate();
}

int LibraryShelfView::totalPages(const Mode mode, const int totalBooks) const {
  if (totalBooks <= 0) return 1;
  if (mode == Mode::CoverShelf) {
    return (totalBooks + COVERS_PER_PAGE - 1) / COVERS_PER_PAGE;
  }
  if (preparedMode_ == Mode::SpineShelf && preparedPage_ == pageIndex_ && !spineSlots_.empty()) {
    const int pageEnd = spineSlots_.back().entry + 1;
    if (pageEnd >= totalBooks) return pageIndex_ + 1;
    const int avgPerPage = std::max(1, pageEnd / (pageIndex_ + 1));
    return std::max(pageIndex_ + 2, (totalBooks + avgPerPage - 1) / avgPerPage);
  }
  return std::max(1, (totalBooks + 17) / 18);
}

bool LibraryShelfView::hasNextPage(const Mode mode, const int totalBooks) const {
  if (totalBooks <= 0) return false;
  if (mode == Mode::CoverShelf) {
    return (pageIndex_ + 1) * COVERS_PER_PAGE < totalBooks;
  }
  if (preparedMode_ == Mode::SpineShelf && preparedPage_ == pageIndex_ && !spineSlots_.empty()) {
    return spineSlots_.back().entry + 1 < totalBooks;
  }
  return pageIndex_ + 1 < totalPages(mode, totalBooks);
}

bool LibraryShelfView::stepPage(const Mode mode, const int delta, const int totalBooks) {
  if (delta == 0 || totalBooks <= 0) return false;
  pendingSyncEntry_ = -1;
  if (delta < 0) {
    if (pageIndex_ <= 0) return false;
    pageIndex_ = std::max(0, pageIndex_ + delta);
    preparedPage_ = -1;
    return true;
  }
  if (!hasNextPage(mode, totalBooks)) return false;
  if (mode == Mode::SpineShelf) {
    if (static_cast<size_t>(pageIndex_ + 1) >= spinePageStarts_.size()) {
      if (spineSlots_.empty()) return false;
      const int nextStart = spineSlots_.back().entry + 1;
      if (nextStart >= totalBooks) return false;
      spinePageStarts_.push_back(nextStart);
    }
    pageIndex_++;
  } else {
    const int maxPage = std::max(0, totalPages(mode, totalBooks) - 1);
    const int next = std::min(maxPage, pageIndex_ + delta);
    if (next == pageIndex_) return false;
    pageIndex_ = next;
  }
  preparedPage_ = -1;
  return true;
}

int LibraryShelfView::firstVisibleEntry() const {
  if (preparedMode_ == Mode::CoverShelf) {
    return coverSlots_.empty() ? 0 : coverSlots_.front().entry;
  }
  return spineSlots_.empty() ? 0 : spineSlots_.front().entry;
}

int LibraryShelfView::lastVisibleEntry() const {
  if (preparedMode_ == Mode::CoverShelf) {
    return coverSlots_.empty() ? 0 : coverSlots_.back().entry;
  }
  return spineSlots_.empty() ? 0 : spineSlots_.back().entry;
}

void LibraryShelfView::requestEntryVisible(const int entry) { pendingSyncEntry_ = entry; }

void LibraryShelfView::syncPendingEntry(const Mode mode, const LayoutMetrics& layout, const int totalBooks,
                                        const Callbacks& cb) {
  if (pendingSyncEntry_ < 0 || totalBooks <= 0) return;
  const int clamped = std::min(pendingSyncEntry_, totalBooks - 1);
  pendingSyncEntry_ = -1;

  if (mode == Mode::CoverShelf) {
    const int targetPage = clamped / COVERS_PER_PAGE;
    if (targetPage != pageIndex_) {
      pageIndex_ = targetPage;
      preparedPage_ = -1;
    }
    return;
  }

  if (preparedMode_ == Mode::SpineShelf && preparedPage_ == pageIndex_ && !spineSlots_.empty()) {
    if (clamped >= spineSlots_.front().entry && clamped <= spineSlots_.back().entry) return;
  }

  for (size_t i = 0; i < spinePageStarts_.size(); ++i) {
    const int start = spinePageStarts_[i];
    const int nextStart = (i + 1 < spinePageStarts_.size()) ? spinePageStarts_[i + 1] : totalBooks;
    if (clamped >= start && clamped < nextStart) {
      if (static_cast<int>(i) != pageIndex_) {
        pageIndex_ = static_cast<int>(i);
        preparedPage_ = -1;
      }
      return;
    }
  }

  if (!spinePageStarts_.empty()) {
    pageIndex_ = static_cast<int>(spinePageStarts_.size()) - 1;
    preparedPage_ = -1;
  }
  while (true) {
    prepareSpinePage(layout, totalBooks, cb);
    if (spineSlots_.empty() || clamped <= spineSlots_.back().entry) break;
    if (!stepPage(Mode::SpineShelf, 1, totalBooks)) break;
  }
}

LibraryShelfView::LayoutMetrics LibraryShelfView::computeLayout(const fui::Rect body, const Mode mode) const {
  LayoutMetrics m;
  const int smallLh = renderer_.getLineHeight(SMALL_FONT_ID);
  const int16_t navH = static_cast<int16_t>(std::max(26, smallLh + 12));
  m.navBar = fui::Rect{body.x, static_cast<int16_t>(body.bottom() - navH), body.width, navH};
  m.bookcase = fui::Rect{body.x, body.y, body.width, static_cast<int16_t>(std::max(0, body.height - navH))};
  m.pillarW = std::clamp(body.width / 38, 8, 13);
  m.innerX = m.bookcase.x + m.pillarW;
  m.innerW = std::max(1, m.bookcase.width - 2 * m.pillarW);
  m.shelfRowH = std::max(1, m.bookcase.height / SHELVES_PER_PAGE);
  m.deckH = 7;
  m.railH = (mode == Mode::CoverShelf) ? std::max(17, smallLh + 6) : 11;

  const int cavityH = std::max(1, m.shelfRowH - m.deckH - m.railH);
  const int colGap = std::max(10, m.innerW / 24);
  const int maxBookW = std::max(20, (m.innerW - 4 * colGap) / 3 - 4);
  const int maxBookH = std::max(30, cavityH - 12);
  m.coverH = std::min(maxBookH, (maxBookW * 3) / 2);
  m.coverW = std::max(16, (m.coverH * 2) / 3);
  return m;
}

bool LibraryShelfView::coverFailed(const std::string& path) const {
  return std::find(failedCoverPaths_.begin(), failedCoverPaths_.end(), path) != failedCoverPaths_.end();
}

void LibraryShelfView::prepareCoverPage(const LayoutMetrics& layout, const int totalBooks, const Callbacks& cb) {
  const int maxPage = std::max(0, totalPages(Mode::CoverShelf, totalBooks) - 1);
  if (pageIndex_ > maxPage) pageIndex_ = maxPage;

  if (preparedMode_ == Mode::CoverShelf && preparedPage_ == pageIndex_ && preparedTotal_ == totalBooks &&
      preparedThumbH_ == layout.coverH) {
    return;
  }

  coverSlots_.clear();
  coverCache_.invalidate();

  const int start = pageIndex_ * COVERS_PER_PAGE;
  const int end = std::min(totalBooks, start + COVERS_PER_PAGE);
  coverSlots_.reserve(static_cast<size_t>(std::max(0, end - start)));

  for (int entry = start; entry < end; ++entry) {
    BookMeta meta;
    if (!cb.readMeta || !cb.readMeta(entry, meta)) continue;
    CoverSlot slot;
    slot.entry = entry;
    slot.path = std::move(meta.path);
    slot.title = std::move(meta.title);
    slot.author = std::move(meta.author);
    slot.isActiveRead = !APP_STATE.openEpubPath.empty() && slot.path == APP_STATE.openEpubPath;
    coverSlots_.push_back(std::move(slot));
  }

  if (cb.releaseIndexForSd) cb.releaseIndexForSd();

  const int thumbPx = UITheme::coverThumbPixels(layout.coverH);
  bool showingLoading = false;
  Rect popupRect{};
  const auto showLoadingOnce = [&] {
    if (showingLoading) return;
    showingLoading = true;
    popupRect = GUI.drawPopup(renderer_, tr(STR_LOADING_POPUP));
    GUI.fillPopupProgress(renderer_, popupRect, 0);
  };

  const auto hasValidBmp = [](const std::string& bmpPath) {
    HalFile f;
    return Storage.openFileForRead("SHF", bmpPath, f) && f.size() > 54;
  };

  for (size_t i = 0; i < coverSlots_.size(); ++i) {
    auto& slot = coverSlots_[i];
    slot.progress = loadBookProgress(slot.path);

    if (coverFailed(slot.path)) continue;

    if (FsHelpers::hasReflowableBookExtension(slot.path)) {
      auto epub = makeUniqueNoThrow<Epub>(slot.path, "/.crosspoint");
      if (!epub) continue;
      const std::string thumbPath = UITheme::getCoverThumbPath(epub->getThumbBmpPath(), layout.coverH);
      if (Storage.exists(thumbPath.c_str())) {
        if (hasValidBmp(thumbPath)) {
          slot.thumbPath = thumbPath;
        } else {
          failedCoverPaths_.push_back(slot.path);
        }
        continue;
      }
      const bool isTextBook = Txt::isTxtOrMd(slot.path);
      const std::string companion = isTextBook ? Txt::findCompanionCoverImage(slot.path) : std::string();
      if (isTextBook && companion.empty()) {
        failedCoverPaths_.push_back(slot.path);
        continue;
      }
      showLoadingOnce();
      GUI.fillPopupProgress(renderer_, popupRect, static_cast<int>(((i + 1) * 90) / coverSlots_.size()));
      bool generated = false;
      if (isTextBook) {
        epub->setupCacheDir();
        generated = CoverToBmpConverter::coverFileToBmpFile(companion, thumbPath, thumbPx);
      } else {
        generated = epub->generateThumbBmpFromSource(thumbPx);
      }
      if (generated && hasValidBmp(thumbPath)) {
        slot.thumbPath = thumbPath;
      } else {
        failedCoverPaths_.push_back(slot.path);
      }
    } else if (FsHelpers::hasXtcExtension(slot.path)) {
      auto xtc = makeUniqueNoThrow<Xtc>(slot.path, "/.crosspoint");
      if (!xtc) continue;
      const std::string thumbPath = xtc->getThumbBmpPath(thumbPx);
      if (Storage.exists(thumbPath.c_str())) {
        if (hasValidBmp(thumbPath)) {
          slot.thumbPath = thumbPath;
        } else {
          failedCoverPaths_.push_back(slot.path);
        }
        continue;
      }
      if (xtc->load()) {
        showLoadingOnce();
        GUI.fillPopupProgress(renderer_, popupRect, static_cast<int>(((i + 1) * 90) / coverSlots_.size()));
        if (xtc->generateThumbBmp(thumbPx) && hasValidBmp(thumbPath)) {
          slot.thumbPath = thumbPath;
        } else {
          failedCoverPaths_.push_back(slot.path);
        }
      } else {
        failedCoverPaths_.push_back(slot.path);
      }
    }
  }

  if (cb.reopenIndexAfterSd) cb.reopenIndexAfterSd();

  preparedMode_ = Mode::CoverShelf;
  preparedPage_ = pageIndex_;
  preparedTotal_ = totalBooks;
  preparedThumbH_ = layout.coverH;
}

void LibraryShelfView::ensureMetricsLoaded() {
  if (metricsLoaded_) return;
  metricsLoaded_ = true;
  metricsCache_.clear();

  HalFile file;
  if (!Storage.openFileForRead("SHF", kMetricsPath, file)) return;
  MetricsHeader header{};
  if (file.read(&header, sizeof(header)) != static_cast<int>(sizeof(header))) return;
  if (header.magic != kMetricsMagic || header.version != kMetricsVersion || header.count > kMaxMetricsEntries) return;

  metricsCache_.resize(header.count);
  const size_t bytes = header.count * sizeof(MetricsRecord);
  if (file.read(metricsCache_.data(), bytes) != static_cast<int>(bytes)) {
    metricsCache_.clear();
  }
}

void LibraryShelfView::flushMetricsIfDirty() {
  if (!metricsDirty_) return;
  metricsDirty_ = false;

  {
    HalFile file;
    if (!Storage.openFileForWrite("SHF", kMetricsTmpPath, file)) return;
    const MetricsHeader header{kMetricsMagic, kMetricsVersion, static_cast<uint32_t>(metricsCache_.size())};
    const size_t bytes = metricsCache_.size() * sizeof(MetricsRecord);
    if (file.write(reinterpret_cast<const uint8_t*>(&header), sizeof(header)) != sizeof(header) ||
        (bytes > 0 && file.write(reinterpret_cast<const uint8_t*>(metricsCache_.data()), bytes) != bytes)) {
      return;
    }
    file.flush();
  }

  Storage.remove(kMetricsPath);
  if (!Storage.rename(kMetricsTmpPath, kMetricsPath)) {
    Storage.remove(kMetricsTmpPath);
  }
}

uint32_t LibraryShelfView::estimatePagesForPath(const std::string& path) {
  ensureMetricsLoaded();

  uint32_t fileSize = 0;
  {
    HalFile f;
    if (Storage.openFileForRead("SHF", path, f)) {
      fileSize = static_cast<uint32_t>(f.fileSize());
    }
  }
  const uint64_t hash = fnv1a64(path);
  for (const auto& rec : metricsCache_) {
    if (rec.pathHash == hash && rec.fileSize == fileSize) return rec.estPages;
  }

  uint32_t estPages = 220;
  if (FsHelpers::hasReflowableBookExtension(path)) {
    const std::string cache = Epub::findCachePath(path, "/.crosspoint");
    ProgressFile::SavedProgress saved;
    const bool hasProgress = ProgressFile::read(cache, saved);
    uint32_t before = 0, through = 0, bookSize = 0, first = 0;
    uint16_t spineCount = 0;
    const uint16_t querySpine = hasProgress ? static_cast<uint16_t>(std::max(0, saved.spineIndex)) : 0u;
    if (BookMetadataCache::readProgressSizes(cache, querySpine, before, through, bookSize, first, &spineCount) &&
        bookSize > 0) {
      if (hasProgress && saved.hasTotalPages && saved.totalPages >= 2 && through > before) {
        const double chapterBytes = static_cast<double>(through - before);
        estPages = static_cast<uint32_t>(std::lround(saved.totalPages * (static_cast<double>(bookSize) / chapterBytes)));
      } else {
        estPages = bookSize / 1600u;
      }
    } else if (FsHelpers::hasEpubExtension(path)) {
      ZipFile zip(path);
      uint64_t htmlBytes = 0;
      if (zip.enumerateFileUncompressedSizes([&htmlBytes](const std::string_view entryPath, const uint32_t size) {
            if (isHtmlContentEntry(entryPath)) htmlBytes += size;
          }) &&
          htmlBytes > 0) {
        estPages = static_cast<uint32_t>(htmlBytes / 1600u);
      } else if (fileSize > 0) {
        estPages = fileSize / 1400u;
      }
    } else if (fileSize > 0) {
      estPages = fileSize / 1500u;
    }
  } else if (FsHelpers::hasXtcExtension(path)) {
    auto xtc = makeUniqueNoThrow<Xtc>(path, "/.crosspoint");
    if (xtc && xtc->load() && xtc->getPageCount() > 0) {
      estPages = xtc->getPageCount();
    } else if (fileSize > 0) {
      estPages = fileSize / 25000u;
    }
  } else if (fileSize > 0) {
    estPages = fileSize / 1500u;
  }

  estPages = std::clamp<uint32_t>(estPages, 40u, 1400u);
  if (metricsCache_.size() < kMaxMetricsEntries) {
    metricsCache_.push_back(MetricsRecord{hash, fileSize, estPages});
    metricsDirty_ = true;
  }
  return estPages;
}

int LibraryShelfView::spineWidthForPages(const uint32_t estPages) const {
  const float scale = std::max(0.5f, renderer_.uiScale());
  const int minW = static_cast<int>(std::lround(42.0f / scale));
  const int maxW = static_cast<int>(std::lround(74.0f / scale));
  const float clamped = static_cast<float>(std::clamp<uint32_t>(estPages, 60u, 1100u));
  const float t = std::clamp((std::log2(clamped) - std::log2(60.0f)) / (std::log2(1100.0f) - std::log2(60.0f)), 0.0f, 1.0f);
  return minW + static_cast<int>(std::lround(t * static_cast<float>(maxW - minW)));
}

int LibraryShelfView::spineHeightForBook(const std::string& title, const std::string& author, const uint32_t estPages,
                                         const int maxSpineH) const {
  static constexpr float kTrimRatios[4] = {0.79f, 0.85f, 0.91f, 0.97f};
  float score = 1.1f;
  if (estPages < 180u) {
    score = 0.25f;
  } else if (estPages < 320u) {
    score = 1.15f;
  } else if (estPages < 520u) {
    score = 2.15f;
  } else {
    score = 2.9f;
  }

  std::string_view groupKey = author;
  if (groupKey.empty()) {
    const size_t sep = title.find_first_of(":#(");
    groupKey = (sep != std::string::npos && sep >= 3) ? std::string_view(title.data(), sep) : std::string_view(title);
  }
  const uint64_t groupHash = fnv1a64Lower(groupKey);
  const float groupBias = (static_cast<int>(groupHash % 5u) - 2) * 0.35f;
  const int tier = std::clamp(static_cast<int>(std::lround(score + groupBias)), 0, 3);

  const uint64_t titleHash = fnv1a64Lower(title);
  const float jitter = (static_cast<int>(titleHash % 5u) - 2) * 0.005f;
  const float ratio = std::clamp(kTrimRatios[tier] + jitter, 0.76f, 0.98f);
  return std::max(40, static_cast<int>(std::lround(static_cast<float>(maxSpineH) * ratio)));
}

void LibraryShelfView::prepareSpinePage(const LayoutMetrics& layout, const int totalBooks, const Callbacks& cb) {
  if (spinePageStarts_.empty()) spinePageStarts_.push_back(0);
  if (pageIndex_ < 0) pageIndex_ = 0;
  if (static_cast<size_t>(pageIndex_) >= spinePageStarts_.size()) {
    pageIndex_ = static_cast<int>(spinePageStarts_.size()) - 1;
  }

  if (preparedMode_ == Mode::SpineShelf && preparedPage_ == pageIndex_ && preparedTotal_ == totalBooks &&
      preparedInnerW_ == layout.innerW) {
    return;
  }

  spineSlots_.clear();
  const int startEntry = spinePageStarts_[static_cast<size_t>(pageIndex_)];
  const int candidateCount = std::min(MAX_SPINES_PER_PAGE, std::max(0, totalBooks - startEntry));
  std::vector<BookMeta> metas;
  metas.reserve(static_cast<size_t>(candidateCount));
  for (int i = 0; i < candidateCount; ++i) {
    BookMeta meta;
    if (cb.readMeta && cb.readMeta(startEntry + i, meta)) {
      metas.push_back(std::move(meta));
    }
  }

  if (cb.releaseIndexForSd) cb.releaseIndexForSd();

  const int usableShelfW = std::max(40, layout.innerW - 8);
  const int cavityH = std::max(50, layout.shelfRowH - layout.deckH - layout.railH);
  const int maxSpineH = std::max(46, cavityH - 10);

  int shelf = 0;
  int cursorX = 0;
  uint8_t prevStyle = 255;

  for (auto& meta : metas) {
    const uint32_t estPages = estimatePagesForPath(meta.path);
    const int spineW = std::min(usableShelfW, spineWidthForPages(estPages));
    if (cursorX > 0 && cursorX + spineW > usableShelfW) {
      shelf++;
      cursorX = 0;
      prevStyle = 255;
      if (shelf >= SHELVES_PER_PAGE) break;
    }

    SpineSlot slot;
    slot.entry = meta.entry;
    slot.path = std::move(meta.path);
    slot.title = std::move(meta.title);
    slot.author = std::move(meta.author);
    slot.progress = loadBookProgress(slot.path);
    slot.isActiveRead = !APP_STATE.openEpubPath.empty() && slot.path == APP_STATE.openEpubPath;
    slot.estPages = estPages;
    slot.shelfIndex = shelf;
    slot.width = spineW;
    slot.height = spineHeightForBook(slot.title, slot.author, estPages, maxSpineH);

    uint8_t style = static_cast<uint8_t>(fnv1a64(slot.path) % 5u);
    if (style == prevStyle) style = static_cast<uint8_t>((style + 1u) % 5u);
    slot.style = style;
    prevStyle = style;

    cursorX += spineW + 1;
    spineSlots_.push_back(std::move(slot));
  }

  flushMetricsIfDirty();
  if (cb.reopenIndexAfterSd) cb.reopenIndexAfterSd();

  if (!spineSlots_.empty()) {
    const int nextStart = spineSlots_.back().entry + 1;
    if (nextStart < totalBooks) {
      const size_t nextIdx = static_cast<size_t>(pageIndex_ + 1);
      if (nextIdx >= spinePageStarts_.size()) {
        spinePageStarts_.push_back(nextStart);
      } else {
        spinePageStarts_[nextIdx] = nextStart;
      }
    }
  }

  preparedMode_ = Mode::SpineShelf;
  preparedPage_ = pageIndex_;
  preparedTotal_ = totalBooks;
  preparedInnerW_ = layout.innerW;
}

void LibraryShelfView::drawBookcaseChrome(const LayoutMetrics& layout, const int shelfCount) const {
  const auto& bc = layout.bookcase;
  const int pW = layout.pillarW;
  const int rightX = bc.right() - pW;

  renderer_.fillRectDither(bc.x, bc.y, pW, bc.height, Color::DarkGray);
  renderer_.fillRectDither(rightX, bc.y, pW, bc.height, Color::DarkGray);

  renderer_.drawLine(bc.x + pW - 1, bc.y, bc.x + pW - 1, bc.bottom() - 1, true);
  renderer_.drawLine(rightX, bc.y, rightX, bc.bottom() - 1, true);
  renderer_.drawLine(bc.x + pW / 2, bc.y, bc.x + pW / 2, bc.bottom() - 1, true);
  renderer_.drawLine(rightX + pW / 2, bc.y, rightX + pW / 2, bc.bottom() - 1, true);

  renderer_.drawLine(bc.x, bc.y, bc.right() - 1, bc.y, true);
  renderer_.fillRectDither(layout.innerX, bc.y + 1, layout.innerW, 3, Color::LightGray);

  for (int row = 0; row < shelfCount; ++row) {
    const int rowY = bc.y + row * layout.shelfRowH;
    if (row > 0) {
      renderer_.fillRectDither(layout.innerX, rowY, layout.innerW, 3, Color::LightGray);
    }
    const int deckY = rowY + layout.shelfRowH - layout.deckH - layout.railH;
    drawShelfDeckAndRail(layout.innerX, layout.innerW, deckY, layout.deckH, layout.railH);
  }
}

void LibraryShelfView::drawShelfDeckAndRail(const int innerX, const int innerW, const int deckY, const int deckH,
                                            const int railH) const {
  renderer_.fillRect(innerX, deckY, innerW, deckH, false);
  renderer_.drawLine(innerX, deckY, innerX + innerW - 1, deckY, true);
  renderer_.drawLine(innerX, deckY, innerX + 6, deckY + deckH - 1, true);
  renderer_.drawLine(innerX + innerW - 1, deckY, innerX + innerW - 7, deckY + deckH - 1, true);

  const int railY = deckY + deckH;
  renderer_.fillRectDither(innerX, railY, innerW, railH, Color::DarkGray);
  renderer_.drawLine(innerX, railY, innerX + innerW - 1, railY, true);
  renderer_.drawLine(innerX, railY + 1, innerX + innerW - 1, railY + 1, false);
  renderer_.drawLine(innerX, railY + railH - 1, innerX + innerW - 1, railY + railH - 1, true);
  if (railH >= 10) {
    renderer_.drawLine(innerX, railY + railH - 3, innerX + innerW - 1, railY + railH - 3, true);
  }
}

void LibraryShelfView::drawBookmarkRibbon(const int rightX, const int topY, const int width, const int height) const {
  const int x = rightX - width;
  renderer_.fillRect(x - 1, topY, width + 2, height + 1, false);
  renderer_.fillRect(x, topY, width, height, true);
  const int notchH = std::max(3, width / 2);
  const int xs[3] = {x, x + width / 2, x + width - 1};
  const int ys[3] = {topY + height, topY + height - notchH, topY + height};
  renderer_.fillPolygon(xs, ys, 3, false);
}

void LibraryShelfView::drawSpineBookmarkTab(const int centerX, const int topY) const {
  constexpr int tabW = 9;
  constexpr int tabH = 7;
  const int x = centerX - tabW / 2;
  const int y = topY - tabH;
  renderer_.fillRect(x - 1, y - 1, tabW + 2, tabH + 2, false);
  renderer_.fillRect(x, y, tabW, tabH, true);
  const int xs[3] = {x + 1, x + tabW / 2, x + tabW - 2};
  const int ys[3] = {y, y + 3, y};
  renderer_.fillPolygon(xs, ys, 3, false);
}

void LibraryShelfView::drawCoverPlaceholderWithTitle(const fui::Rect rect, const CoverSlot& slot) const {
  renderer_.fillRect(rect.x, rect.y, rect.width, rect.height, false);
  renderer_.fillRect(rect.x, rect.y, 4, rect.height, true);
  renderer_.fillRectDither(rect.x + 4, rect.y, 2, rect.height, Color::LightGray);
  renderer_.drawRect(rect.x, rect.y, rect.width, rect.height, 1, true);

  const int padX = 9;
  const int textW = std::max(10, rect.width - padX - 5);
  const int textX = rect.x + padX;
  int y = rect.y + 10;

  const auto lines = renderer_.wrappedText(SMALL_FONT_ID, slot.title.c_str(), textW, 4, EpdFontFamily::BOLD);
  const int lh = renderer_.getLineHeight(SMALL_FONT_ID);
  for (const auto& line : lines) {
    if (y + lh > rect.bottom() - 22) break;
    renderer_.drawText(SMALL_FONT_ID, textX, y, line.c_str(), true, EpdFontFamily::BOLD);
    y += lh;
  }

  if (!slot.author.empty() && rect.bottom() - lh - 8 > y) {
    const std::string author = renderer_.truncatedText(SMALL_FONT_ID, slot.author.c_str(), textW, EpdFontFamily::REGULAR);
    renderer_.drawText(SMALL_FONT_ID, textX, rect.bottom() - lh - 8, author.c_str(), true, EpdFontFamily::REGULAR);
  }
}

void LibraryShelfView::renderCoverShelf(UiAppHost::UiScreen& screen, const LayoutMetrics& layout,
                                        const int selectedEntry, const bool showSelection,
                                        const fui::ActionId bookAction) {
  coverCache_.prepare();
  drawBookcaseChrome(layout, SHELVES_PER_PAGE);

  const int colGap = std::max(8, (layout.innerW - 3 * (layout.coverW + 4)) / 4);
  const int smallLh = renderer_.getLineHeight(SMALL_FONT_ID);

  for (size_t i = 0; i < coverSlots_.size() && i < COVERS_PER_PAGE; ++i) {
    const auto& slot = coverSlots_[i];
    const int row = static_cast<int>(i / 3);
    const int col = static_cast<int>(i % 3);

    const int rowY = layout.bookcase.y + row * layout.shelfRowH;
    const int deckY = rowY + layout.shelfRowH - layout.deckH - layout.railH;
    const int railY = deckY + layout.deckH;

    const int bookX = layout.innerX + colGap + col * (layout.coverW + 4 + colGap);
    const int bookY = deckY + 2 - layout.coverH;
    const fui::Rect coverRect{static_cast<int16_t>(bookX), static_cast<int16_t>(bookY),
                              static_cast<int16_t>(layout.coverW), static_cast<int16_t>(layout.coverH)};

    // Drop shadow to the right of the page block.
    renderer_.fillRectDither(bookX + layout.coverW + 3, bookY + 4, 4, layout.coverH - 3, Color::LightGray);

    // Right page-block edge gives upright books physical thickness.
    renderer_.fillRect(bookX + layout.coverW, bookY + 1, 3, layout.coverH - 2, false);
    renderer_.drawLine(bookX + layout.coverW + 1, bookY + 2, bookX + layout.coverW + 1, bookY + layout.coverH - 2,
                       false);
    renderer_.drawRect(bookX + layout.coverW - 1, bookY + 1, 4, layout.coverH - 2, 1, true);

    if (!slot.thumbPath.empty()) {
      coverCache_.paint(coverRect, i, slot.thumbPath);
    } else {
      drawCoverPlaceholderWithTitle(coverRect, slot);
    }

    if (slot.isActiveRead) {
      drawBookmarkRibbon(bookX + layout.coverW - 5, bookY + 1, 8, 16);
    }

    if (showSelection && slot.entry == selectedEntry) {
      renderer_.drawRect(bookX - 3, bookY - 3, layout.coverW + 9, layout.coverH + 6, 3, true);
    }

    // Progress bar or FINISHED pill on the wooden front rail beneath the book.
    if (slot.progress == 100) {
      const char* fin = tr(STR_LIBRARY_FINISHED);
      const int finW = renderer_.getTextWidth(SMALL_FONT_ID, fin, EpdFontFamily::BOLD);
      const int pillW = std::min(layout.coverW, finW + 10);
      const int pillH = std::max(11, layout.railH - 4);
      const int pillX = bookX + (layout.coverW - pillW) / 2;
      const int pillY = railY + (layout.railH - pillH) / 2;
      renderer_.fillRect(pillX, pillY, pillW, pillH, false);
      renderer_.drawRect(pillX, pillY, pillW, pillH, 1, true);
      renderer_.drawText(SMALL_FONT_ID, pillX + (pillW - finW) / 2, pillY + (pillH - smallLh) / 2, fin, true,
                         EpdFontFamily::BOLD);
    } else if (slot.progress > 0) {
      char pctBuf[8];
      snprintf(pctBuf, sizeof(pctBuf), "%d%%", slot.progress);
      const int pctW = renderer_.getTextWidth(SMALL_FONT_ID, pctBuf, EpdFontFamily::BOLD);
      const int pillW = layout.coverW + 2;
      const int pillH = std::max(11, layout.railH - 4);
      const int pillX = bookX - 1;
      const int pillY = railY + (layout.railH - pillH) / 2;
      renderer_.fillRect(pillX, pillY, pillW, pillH, false);
      renderer_.drawRect(pillX, pillY, pillW, pillH, 1, true);

      const int barX = pillX + 3;
      const int barH = std::max(4, pillH - 6);
      const int barY = pillY + (pillH - barH) / 2;
      const int barW = std::max(10, pillW - pctW - 10);
      renderer_.drawRect(barX, barY, barW, barH, 1, true);
      const int innerW = std::max(1, barW - 2);
      const int fillW = std::clamp((innerW * slot.progress) / 100, 1, innerW);
      renderer_.fillRect(barX + 1, barY + 1, fillW, std::max(1, barH - 2), true);

      renderer_.drawText(SMALL_FONT_ID, pillX + pillW - pctW - 3, pillY + (pillH - smallLh) / 2, pctBuf, true,
                         EpdFontFamily::BOLD);
    }

    const fui::Rect hitRect{static_cast<int16_t>(bookX - 4), static_cast<int16_t>(bookY - 2),
                            static_cast<int16_t>(layout.coverW + 10),
                            static_cast<int16_t>(layout.coverH + layout.deckH + layout.railH)};
    screen.frame().hit(hitRect, bookAction, static_cast<int16_t>(slot.entry), fui::InputTouch | fui::InputLongPress);
  }
}

void LibraryShelfView::drawSpineText(const int spineX, const int spineW, const int textTopY, const int textBotY,
                                     const std::string& title, const std::string& author, const bool lightText) const {
  const int availH = textBotY - textTopY;
  const int availW = spineW - 6;
  if (availH < 16 || availW < 10) return;

  const auto savedOri = renderer_.getOrientation();
  if (savedOri != GfxRenderer::Portrait && savedOri != GfxRenderer::PortraitInverted) return;

  const int portraitW = renderer_.getScreenWidth();
  const int titleLh = renderer_.getLineHeight(UI_10_FONT_ID);
  const int authorLh = renderer_.getLineHeight(SMALL_FONT_ID);

  std::vector<std::string> titleLines;
  const bool fitsOneLine = renderer_.getTextWidth(UI_10_FONT_ID, title.c_str(), EpdFontFamily::BOLD) <= availH;
  const int neededForTwoWithAuthor = titleLh * 2 + (author.empty() ? 0 : authorLh + 2);
  if (fitsOneLine) {
    titleLines.push_back(title);
  } else if (availW >= neededForTwoWithAuthor) {
    titleLines = renderer_.wrappedText(UI_10_FONT_ID, title.c_str(), availH, 2, EpdFontFamily::BOLD);
  } else if (author.empty() && availW >= titleLh * 2) {
    titleLines = renderer_.wrappedText(UI_10_FONT_ID, title.c_str(), availH, 2, EpdFontFamily::BOLD);
  } else {
    titleLines.push_back(renderer_.truncatedText(UI_10_FONT_ID, title.c_str(), availH, EpdFontFamily::BOLD));
  }

  const int titleBandW = static_cast<int>(titleLines.size()) * titleLh;
  const bool showAuthor = !author.empty() && (titleBandW + authorLh + 1 <= availW);
  std::string authorLine;
  if (showAuthor) {
    authorLine = renderer_.truncatedText(SMALL_FONT_ID, author.c_str(), availH, EpdFontFamily::REGULAR);
  }

  const int totalBandW = titleBandW + (showAuthor ? authorLh + 1 : 0);
  const int spineRightLy = portraitW - (spineX + spineW);
  int curLy = spineRightLy + (spineW - totalBandW) / 2;

  OrientationGuard guard(renderer_);
  renderer_.setOrientation(savedOri == GfxRenderer::Portrait ? GfxRenderer::LandscapeCounterClockwise
                                                           : GfxRenderer::LandscapeClockwise);

  const bool drawBlack = !lightText;
  for (const auto& line : titleLines) {
    const int lineW = renderer_.getTextWidth(UI_10_FONT_ID, line.c_str(), EpdFontFamily::BOLD);
    const int lX = textTopY + std::max(0, (availH - lineW) / 2);
    renderer_.drawText(UI_10_FONT_ID, lX, curLy, line.c_str(), drawBlack, EpdFontFamily::BOLD);
    curLy += titleLh;
  }

  if (showAuthor && !authorLine.empty()) {
    curLy += 1;
    const int lineW = renderer_.getTextWidth(SMALL_FONT_ID, authorLine.c_str(), EpdFontFamily::REGULAR);
    const int lX = textTopY + std::max(0, (availH - lineW) / 2);
    renderer_.drawText(SMALL_FONT_ID, lX, curLy, authorLine.c_str(), drawBlack, EpdFontFamily::REGULAR);
  }
}

void LibraryShelfView::renderSpineShelf(UiAppHost::UiScreen& screen, const LayoutMetrics& layout,
                                        const int selectedEntry, const bool showSelection,
                                        const fui::ActionId bookAction) {
  drawBookcaseChrome(layout, SHELVES_PER_PAGE);

  int shelfCursorX[SHELVES_PER_PAGE] = {layout.innerX + 4, layout.innerX + 4, layout.innerX + 4};

  for (const auto& slot : spineSlots_) {
    const int row = slot.shelfIndex;
    if (row < 0 || row >= SHELVES_PER_PAGE) continue;

    const int rowY = layout.bookcase.y + row * layout.shelfRowH;
    const int deckY = rowY + layout.shelfRowH - layout.deckH - layout.railH;
    const int x = shelfCursorX[row];
    const int y = deckY + 2 - slot.height;
    const int w = slot.width;
    const int h = slot.height;
    shelfCursorX[row] += w + 1;

    // Subtle spine-to-spine shadow on the right edge.
    renderer_.fillRectDither(x + w, y + 3, 2, h - 3, Color::LightGray);

    bool lightText = false;
    int textTopY = y + 10;
    int textBotY = y + h - 14;
    int textX = x;
    int textW = w;

    switch (slot.style) {
      case 0:  // Dark banded
        lightText = true;
        renderer_.fillRect(x, y, w, h, true);
        renderer_.drawLine(x + 2, y + 6, x + w - 3, y + 6, false);
        renderer_.drawLine(x + 2, y + 9, x + w - 3, y + 9, false);
        drawDiamond(renderer_, x + w / 2, y + 16, 3, false);
        renderer_.drawLine(x + 2, y + h - 9, x + w - 3, y + h - 9, false);
        renderer_.drawLine(x + 2, y + h - 6, x + w - 3, y + h - 6, false);
        textTopY = y + 23;
        textBotY = y + h - 22;
        break;
      case 1:  // Linen label
        lightText = false;
        renderer_.fillRectDither(x, y, w, h, Color::LightGray);
        renderer_.drawRect(x, y, w, h, 1, true);
        renderer_.drawLine(x + 2, y + h - 9, x + w - 3, y + h - 9, true);
        renderer_.drawLine(x + 2, y + h - 6, x + w - 3, y + h - 6, true);
        {
          const int px = x + 3;
          const int pw = std::max(12, w - 6);
          const int py = y + 10;
          const int ph = std::max(30, h - 24);
          renderer_.fillRect(px, py, pw, ph, false);
          renderer_.drawRect(px, py, pw, ph, 1, true);
          textX = px;
          textW = pw;
          textTopY = py + 4;
          textBotY = py + ph - 10;
        }
        break;
      case 2:  // Two-tone
        lightText = false;
        renderer_.fillRect(x, y, w, h, false);
        renderer_.drawRect(x, y, w, h, 1, true);
        {
          const int capH = std::max(16, h / 7);
          renderer_.fillRect(x, y, w, capH, true);
          drawDiamond(renderer_, x + w / 2, y + capH / 2, 3, false);
          textTopY = y + capH + 6;
          textBotY = y + h - 18;
        }
        break;
      case 3:  // Cream paperback
        lightText = false;
        renderer_.fillRect(x, y, w, h, false);
        renderer_.drawRect(x, y, w, h, 1, true);
        renderer_.drawLine(x + 2, y + 2, x + 2, y + h - 3, true);
        textTopY = y + 10;
        textBotY = y + h - 18;
        break;
      default:  // Dark cloth with gray endbands
        lightText = true;
        renderer_.fillRect(x, y, w, h, true);
        renderer_.fillRectDither(x + 1, y + 1, w - 2, 10, Color::LightGray);
        renderer_.fillRectDither(x + 1, y + h - 11, w - 2, 10, Color::LightGray);
        renderer_.drawRect(x, y, w, h, 1, true);
        renderer_.drawLine(x + 1, y + 11, x + w - 2, y + 11, false);
        renderer_.drawLine(x + 1, y + h - 12, x + w - 2, y + h - 12, false);
        textTopY = y + 16;
        textBotY = y + h - 25;
        break;
    }

    drawSpineText(textX, textW, textTopY, textBotY, slot.title, slot.author, lightText);

    if (slot.isActiveRead) {
      drawSpineBookmarkTab(x + w / 2, y);
    }

    // Bottom progress cue: dot when finished, micro bar when in progress.
    const int cueY = (slot.style == 1)
                         ? (y + h - 18)
                         : (slot.style == 4 ? (y + h - 17) : (slot.style == 0 ? (y + h - 16) : (y + h - 10)));
    if (slot.progress == 100) {
      renderer_.fillRect(x + w / 2 - 2, cueY - 2, 4, 4, !lightText);
    } else if (slot.progress > 0) {
      const int barW = std::max(10, w - 10);
      const int barX = x + (w - barW) / 2;
      const int barY = cueY - 2;
      renderer_.drawRect(barX, barY, barW, 4, 1, !lightText);
      const int fillW = std::clamp(((barW - 2) * slot.progress) / 100, 1, std::max(1, barW - 2));
      renderer_.fillRect(barX + 1, barY + 1, fillW, 2, !lightText);
    }

    if (showSelection && slot.entry == selectedEntry) {
      renderer_.drawRect(x - 1, y - 1, w + 2, h + 2, 2, true);
      const int cx = x + w / 2;
      const int py = std::max(rowY + 2, y - 6);
      const int xs[3] = {cx - 4, cx + 4, cx};
      const int ys[3] = {py, py, py + 4};
      renderer_.fillPolygon(xs, ys, 3, true);
    }

    const fui::Rect hitRect{static_cast<int16_t>(x), static_cast<int16_t>(y), static_cast<int16_t>(w),
                            static_cast<int16_t>(h)};
    screen.frame().hit(hitRect, bookAction, static_cast<int16_t>(slot.entry), fui::InputTouch | fui::InputLongPress);
  }
}

void LibraryShelfView::drawNavBar(UiAppHost::UiScreen& screen, const fui::Rect navBar, const Mode mode,
                                  const int totalBooks, const fui::ActionId pageAction) const {
  renderer_.fillRect(navBar.x, navBar.y, navBar.width, navBar.height, false);
  renderer_.drawLine(navBar.x, navBar.y, navBar.right() - 1, navBar.y, true);

  const int smallLh = renderer_.getLineHeight(SMALL_FONT_ID);
  const int textY = navBar.y + (navBar.height - smallLh) / 2;
  const int16_t btnW = 44;

  const bool prevEnabled = hasPrevPage();
  const bool nextEnabled = hasNextPage(mode, totalBooks);

  const int ltW = renderer_.getTextWidth(SMALL_FONT_ID, "<", EpdFontFamily::BOLD);
  if (prevEnabled) {
    renderer_.drawText(SMALL_FONT_ID, navBar.x + (btnW - ltW) / 2, textY, "<", true, EpdFontFamily::BOLD);
    screen.frame().hit(fui::Rect{navBar.x, navBar.y, btnW, navBar.height}, pageAction, -1, fui::InputTouch);
  }

  const int gtW = renderer_.getTextWidth(SMALL_FONT_ID, ">", EpdFontFamily::BOLD);
  if (nextEnabled) {
    renderer_.drawText(SMALL_FONT_ID, navBar.right() - btnW + (btnW - gtW) / 2, textY, ">", true, EpdFontFamily::BOLD);
    screen.frame().hit(fui::Rect{static_cast<int16_t>(navBar.right() - btnW), navBar.y, btnW, navBar.height},
                       pageAction, 1, fui::InputTouch);
  }

  char statusBuf[64];
  snprintf(statusBuf, sizeof(statusBuf), tr(STR_LIBRARY_SHELF_PAGE), pageIndex_ + 1, totalPages(mode, totalBooks),
           totalBooks);
  const int availCenterW = std::max(20, navBar.width - 2 * btnW - 8);
  const std::string label =
      renderer_.truncatedText(SMALL_FONT_ID, statusBuf, availCenterW, EpdFontFamily::REGULAR);
  const int labelW = renderer_.getTextWidth(SMALL_FONT_ID, label.c_str(), EpdFontFamily::REGULAR);
  renderer_.drawText(SMALL_FONT_ID, navBar.x + (navBar.width - labelW) / 2, textY, label.c_str(), true,
                     EpdFontFamily::REGULAR);
}

void LibraryShelfView::build(UiAppHost::UiScreen& screen, const Mode mode, const int selectedEntry,
                             const bool showSelection, const fui::ActionId bookAction, const fui::ActionId pageAction,
                             const Callbacks& cb) {
  const int totalBooks = cb.totalBooks ? cb.totalBooks() : 0;
  if (totalBooks <= 0) return;

  const fui::Rect body = screen.body();
  if (body.height < 80 || body.width < 120) return;

  const LayoutMetrics layout = computeLayout(body, mode);
  syncPendingEntry(mode, layout, totalBooks, cb);
  if (mode == Mode::CoverShelf) {
    prepareCoverPage(layout, totalBooks, cb);
    renderCoverShelf(screen, layout, selectedEntry, showSelection, bookAction);
  } else {
    prepareSpinePage(layout, totalBooks, cb);
    renderSpineShelf(screen, layout, selectedEntry, showSelection, bookAction);
  }
  drawNavBar(screen, layout.navBar, mode, totalBooks, pageAction);
}
