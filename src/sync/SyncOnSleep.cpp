#include <CrossPointPosition.h>
#include <Epub.h>
#include <HalStorage.h>
#include <KOReaderCredentialStore.h>
#include <Logging.h>
#include <ProgressComparison.h>
#include <ProgressMapper.h>

#include <memory>
#include <optional>
#include <utility>

#include "SyncEngine.h"

namespace {
struct SleepBook {
  std::string path;
  CrossPointPosition position;
  KOReaderProgress progress;  // filled by prepareSleepSync()
};
// Lives only between the reader's pre-sleep hook and syncOnSleep().
std::optional<SleepBook> sleepBook;

CrossPointPosition mapRemoteProgress(const std::shared_ptr<Epub>& epub, GfxRenderer& renderer,
                                     const KOReaderProgress& progress, const int currentSpineIndex,
                                     const int totalPagesInCurrentSpine) {
  const SavedProgressPosition koPos = {progress.progress, progress.percentage};
  CrossPointPosition mapped =
      ProgressMapper::toCrossPoint(epub, koPos, renderer, currentSpineIndex, totalPagesInCurrentSpine);
  if (!mapped.hasVisibleTextOffset && progress.position.has_value()) {
    // Skip re-resolving the XPath toCrossPoint already tried.
    const bool sameXPath = progress.position->xpath == progress.progress;
    if (const auto richMapped = ProgressMapper::fromRichPosition(epub, *progress.position, renderer, sameXPath)) {
      mapped = *richMapped;
    }
  }
  return mapped;
}
}  // namespace

KOReaderProgress syncEngine::localProgress(const std::string& documentHash, const std::string& bookPath, Epub* epub,
                                           const CrossPointPosition& position, const SavedProgressPosition& saved) {
  KOReaderProgress progress;
  progress.document = documentHash;
  progress.progress = saved.xpath;
  progress.percentage = saved.percentage;

  // Rich position for server profiles that explicitly support the CrossPoint extension.
  // The HTTP client enforces the same boundary before serializing the extension.
  if (KOREADER_STORE.supportsRichProgress()) {
    KOReaderRichPosition pos;
    const float pct = saved.percentage < 0.0f ? 0.0f : saved.percentage > 1.0f ? 1.0f : saved.percentage;
    pos.pctQ = static_cast<uint32_t>(pct * 1000000.0f + 0.5f);
    pos.spineIndex = static_cast<uint16_t>(position.spineIndex);
    pos.pageNumber = static_cast<uint16_t>(position.pageNumber);
    pos.totalPages = static_cast<uint16_t>(position.totalPages > 0 ? position.totalPages : 1);
    if (position.hasParagraphIndex) {
      pos.paragraphIndex = position.paragraphIndex;
    }
    pos.xpath = saved.xpath;
    progress.position = std::move(pos);
  }

  // Optionally include document metadata (KOReader PR #15306)
  if (KOREADER_STORE.getSendMetadata()) {
    KOReaderMetadata meta;
    const auto lastSlash = bookPath.rfind('/');
    meta.filename = (lastSlash != std::string::npos) ? bookPath.substr(lastSlash + 1) : bookPath;
    if (epub) {
      meta.title = epub->getTitle();
      meta.authors = epub->getAuthor();
      if (KOREADER_STORE.supportsExtendedMetadata()) {
        Epub::SyncMetadata syncMetadata;
        if (epub->loadSyncMetadata(syncMetadata)) {
          meta.isbn = std::move(syncMetadata.isbn);
          meta.asin = std::move(syncMetadata.asin);
          meta.series = std::move(syncMetadata.series);
          meta.seriesIndex = syncMetadata.seriesIndex;
        } else {
          LOG_DBG("SYNC", "Could not read extended EPUB metadata; sending core metadata only");
        }
      }
    } else {
      LOG_ERR("SYNC", "Epub unavailable for metadata; sending filename only");
    }
    // Plugin sidecar fields ("<book>.meta.json", written at download time via
    // the catalog sidecar mechanism or /api/plugin-fs) ride along so a custom
    // sync server can route progress by a service book id.
    // A missing sidecar (the common case) leaves extraJson empty.
    Storage.readFileToString("SYNC", bookPath + ".meta.json", 2 * 1024, meta.extraJson);
    progress.metadata = std::move(meta);
  }
  return progress;
}

CrossPointPosition syncEngine::resolveRemotePosition(const std::shared_ptr<Epub>& epub, GfxRenderer& renderer,
                                                     KOReaderProgress& primary,
                                                     const std::optional<KOReaderProgress>& alternate,
                                                     const int currentSpineIndex, const int totalPagesInCurrentSpine) {
  CrossPointPosition resolved =
      mapRemoteProgress(epub, renderer, primary, currentSpineIndex, totalPagesInCurrentSpine);
  if (alternate.has_value()) {
    const CrossPointPosition alternatePos =
        mapRemoteProgress(epub, renderer, *alternate, currentSpineIndex, totalPagesInCurrentSpine);
    if (selectRemoteRecord(resolved, primary.percentage, alternatePos, alternate->percentage) ==
        RemoteRecordChoice::Alternate) {
      primary = *alternate;
      resolved = alternatePos;
      LOG_DBG("SYNC", "Selected alternate remote record after mapped-position comparison");
    } else {
      LOG_DBG("SYNC", "Kept primary remote record after mapped-position comparison");
    }
  }
  return resolved;
}

void syncEngine::noteSleepBook(const std::string& bookPath, const CrossPointPosition& position) {
  sleepBook = SleepBook{bookPath, position, {}};
}

void syncEngine::sleepBookMoved(const std::string& from, const std::string& to) {
  if (sleepBook && sleepBook->path == from) sleepBook->path = to;
}

bool syncEngine::sleepSyncPending() { return sleepBook.has_value(); }

bool syncEngine::prepareSleepSync() {
  if (!sleepBook) return false;
  // Metadata only, as the manual sync does: no CSS, and no cache rebuild when it is missing.
  auto epub = std::make_shared<Epub>(sleepBook->path, "/.crosspoint");
  epub->setupCacheDir();
  if (!epub->load(false, true)) {
    LOG_ERR("SYNC", "Sync on sleep: could not load the book");
    sleepBook.reset();
    return false;
  }
  sleepBook->progress = localProgress("", sleepBook->path, epub.get(), sleepBook->position,
                                      ProgressMapper::toSavedProgress(epub, sleepBook->position));
  return true;
}

void syncEngine::syncOnSleep() {
  if (!sleepBook) return;
  const SleepBook book = std::move(*sleepBook);
  sleepBook.reset();
  KOReaderProgress progress = book.progress;

  LOG_INF("SYNC", "Sync on sleep: contacting the server");
  const Pull remote = pull(book.path, false);
  if (remote.documentHash.empty() || !remote.extensionsSynced) {
    LOG_ERR("SYNC", "Sync on sleep: stopped before progress");
    return;
  }
  // Never move the server backwards without the user: a further remote position waits for a manual sync.
  const bool upload = remote.result == KOReaderSyncClient::NOT_FOUND ||
                      (remote.result == KOReaderSyncClient::OK && progress.percentage >= remote.remote.percentage);
  if (!upload) {
    LOG_INF("SYNC", "Sync on sleep: progress not uploaded (result=%d remote=%.4f local=%.4f)", remote.result,
            remote.remote.percentage, progress.percentage);
    return;
  }
  progress.document = remote.documentHash;
  const KOReaderSyncClient::Error result = push(progress);
  LOG_INF("SYNC", "Sync on sleep: progress upload result=%d", result);
}
