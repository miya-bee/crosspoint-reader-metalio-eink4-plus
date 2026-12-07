#pragma once

#include <Xtc.h>

#include <cstdlib>
#include <memory>
#include <string>

#include "ReaderActivity.h"

#if FREEINK_DEVICE_METALIO_EINK4_PLUS
#include <HalMemory.h>

#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#endif

class XtcReaderActivity final : public ReaderActivity {
  std::shared_ptr<Xtc> xtc;
#if FREEINK_DEVICE_METALIO_EINK4_PLUS
  enum class PrefetchState { Idle, Pending, Ready };

  HalMemory::PsramBuffer bookPageBuffer;
  HalMemory::PsramBuffer prefetchBuffer;
  bool prefetchDisabled = false;
  TaskHandle_t prefetchTask = nullptr;
  StaticSemaphore_t prefetchStoppedStorage{};
  SemaphoreHandle_t prefetchStopped = nullptr;
  std::atomic<PrefetchState> prefetchState{PrefetchState::Idle};
  std::atomic<bool> cancelPrefetch{false};
  std::atomic<bool> stopPrefetch{false};
  // Pending belongs to the worker. Ready and Idle belong to the render task.
  uint32_t prefetchPage = 0;
  size_t prefetchCapacity = 0;
  size_t nextPrefetchCapacity = 0;

  void schedulePrefetch(uint32_t page, size_t capacity);
  bool usePrefetch(uint32_t page);
  void runPrefetch();
  void stopPrefetchWorker();
#endif
  uint32_t currentPage = 0;
  mutable xtc::ChapterInfo currentChapter{};
  mutable bool currentChapterValid = false;

  enum class StatusBarOverlayPosition { Bottom, Top };
  struct StatusBarInfo {
    int currentPage;
    int pageCount;
    std::string title;
  };

  void renderPage();
  void openChapterSelection();
  void renderStatusBarOverlay(GfxRenderer& renderer, StatusBarOverlayPosition position) const;
  StatusBarInfo getStatusBarInfo() const;
  void saveProgress() const;
  void loadProgress();

  bool loadBook() override;
  std::string getBookTitle() const override { return xtc ? xtc->getTitle() : ""; }
  std::string getBookAuthor() const override { return xtc ? xtc->getAuthor() : ""; }
  std::string getBookThumbBmpPath() const override { return xtc ? xtc->getThumbBmpPath() : ""; }
  bool handleFormatInput() override;
  bool usesRightToLeftPageTurns() const override { return xtc && xtc->usesRightToLeftPageTurns(); }
  void renderBook() override;
  void applyInitialOrientation() override;

 public:
  explicit XtcReaderActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string bookPath,
                             bool allowFastInitialRefresh)
      : ReaderActivity("XtcReader", renderer, mappedInput, std::move(bookPath), allowFastInitialRefresh) {}
  ~XtcReaderActivity() override;
  void onExit() override;

  bool pageTurn(bool isForward) override;
  bool skipPages(int amount) override;
  bool isAtEndOfBook() const override;
  void onReturnFromEndOfBook() override;

  ScreenshotInfo getScreenshotInfo() const override;
};
