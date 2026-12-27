#pragma once

#include <FreeInkUICore.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "components/HomeCoverCache.h"
#include "components/UiAppHost.h"

class GfxRenderer;

class LibraryShelfView {
 public:
  enum class Mode : uint8_t {
    CoverShelf = 1,
    SpineShelf = 2,
  };

  struct BookMeta {
    int entry = -1;
    std::string path;
    std::string title;
    std::string author;
  };

  struct Callbacks {
    std::function<int()> totalBooks;
    std::function<bool(int entry, BookMeta& out)> readMeta;
    std::function<void()> releaseIndexForSd;
    std::function<void()> reopenIndexAfterSd;
  };

  explicit LibraryShelfView(GfxRenderer& renderer);

  void begin();
  void reset();
  void invalidateCovers();
  bool consumePopupDrawn();

  int currentPage() const { return pageIndex_; }
  int totalPages(Mode mode, int totalBooks) const;
  bool hasPrevPage() const { return pageIndex_ > 0; }
  bool hasNextPage(Mode mode, int totalBooks) const;

  bool stepPage(Mode mode, int delta, int totalBooks);
  void requestEntryVisible(int entry);
  int firstVisibleEntry() const;
  int lastVisibleEntry() const;

  void build(UiAppHost::UiScreen& screen, Mode mode, int selectedEntry, bool showSelection,
             freeink::ui::ActionId bookAction, freeink::ui::ActionId pageAction, const Callbacks& cb);

 private:
  static constexpr int COVERS_PER_PAGE = 9;
  static constexpr int SHELVES_PER_PAGE = 3;
  static constexpr int MAX_SPINES_PER_PAGE = 27;

  struct SpineSlot {
    int entry = -1;
    std::string path;
    std::string title;
    std::string author;
    int progress = -1;
    bool isActiveRead = false;
    uint32_t estPages = 240;
    int shelfIndex = 0;
    int width = 44;
    int height = 120;
    uint8_t style = 0;
  };

  struct CoverSlot {
    int entry = -1;
    std::string path;
    std::string title;
    std::string author;
    std::string thumbPath;
    int progress = -1;
    bool isActiveRead = false;
  };

  struct MetricsRecord {
    uint64_t pathHash = 0;
    uint32_t fileSize = 0;
    uint32_t estPages = 0;
  };

  struct LayoutMetrics {
    freeink::ui::Rect bookcase{};
    freeink::ui::Rect navBar{};
    int pillarW = 10;
    int innerX = 0;
    int innerW = 0;
    int shelfRowH = 0;
    int deckH = 7;
    int railH = 16;
    int coverW = 80;
    int coverH = 120;
  };

  LayoutMetrics computeLayout(freeink::ui::Rect body, Mode mode) const;

  void syncPendingEntry(Mode mode, const LayoutMetrics& layout, int totalBooks, const Callbacks& cb);
  void prepareCoverPage(const LayoutMetrics& layout, int totalBooks, const Callbacks& cb);
  void prepareSpinePage(const LayoutMetrics& layout, int totalBooks, const Callbacks& cb);

  void drawBookcaseChrome(const LayoutMetrics& layout, int shelfCount) const;
  void drawShelfDeckAndRail(int innerX, int innerW, int deckY, int deckH, int railH) const;
  void drawNavBar(UiAppHost::UiScreen& screen, freeink::ui::Rect navBar, Mode mode, int totalBooks,
                  freeink::ui::ActionId pageAction) const;

  void renderCoverShelf(UiAppHost::UiScreen& screen, const LayoutMetrics& layout, int selectedEntry,
                        bool showSelection, freeink::ui::ActionId bookAction);
  void renderSpineShelf(UiAppHost::UiScreen& screen, const LayoutMetrics& layout, int selectedEntry,
                        bool showSelection, freeink::ui::ActionId bookAction);

  void drawCoverPlaceholderWithTitle(freeink::ui::Rect rect, const CoverSlot& slot) const;
  void drawBookmarkRibbon(int rightX, int topY, int width, int height) const;
  void drawSpineBookmarkTab(int centerX, int topY) const;
  void drawSpineText(int spineX, int spineW, int textTopY, int textBotY, const std::string& title,
                     const std::string& author, bool lightText) const;

  void ensureMetricsLoaded();
  void flushMetricsIfDirty();
  uint32_t estimatePagesForPath(const std::string& path);
  int spineWidthForPages(uint32_t estPages) const;
  int spineHeightForBook(const std::string& title, const std::string& author, uint32_t estPages, int maxSpineH) const;
  bool coverFailed(const std::string& path) const;

  GfxRenderer& renderer_;
  HomeCoverCache coverCache_;
  bool cacheBegun_ = false;

  int pageIndex_ = 0;
  int pendingSyncEntry_ = -1;
  Mode preparedMode_ = Mode::CoverShelf;
  int preparedPage_ = -1;
  int preparedTotal_ = -1;
  int preparedThumbH_ = 0;
  int preparedInnerW_ = 0;

  std::vector<CoverSlot> coverSlots_;
  std::vector<SpineSlot> spineSlots_;
  std::vector<int> spinePageStarts_;
  std::vector<std::string> failedCoverPaths_;

  std::vector<MetricsRecord> metricsCache_;
  bool metricsLoaded_ = false;
  bool metricsDirty_ = false;
  bool popupDrawn_ = false;
};
