#include "XtcReaderActivity.h"

#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Memory.h>

#include <algorithm>
#include <cstring>

#include "CrossPointSettings.h"
#include "ProgressFile.h"
#include "ReaderActivity.h"
#include "ReaderUtils.h"
#include "XtcReaderChapterSelectionActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"

#if FREEINK_DEVICE_METALIO_EINK4_PLUS
#include <HalMemory.h>
#include <esp32-hal-cpu.h>
#include <esp_timer.h>
#endif

XtcReaderActivity::~XtcReaderActivity() {
#if FREEINK_DEVICE_METALIO_EINK4_PLUS
  stopPrefetchWorker();
#endif
}

void XtcReaderActivity::onExit() {
#if FREEINK_DEVICE_METALIO_EINK4_PLUS
  stopPrefetchWorker();
  bookPageBuffer.reset();
#endif
  ReaderActivity::onExit();
}

#if FREEINK_DEVICE_METALIO_EINK4_PLUS
void XtcReaderActivity::schedulePrefetch(uint32_t page, size_t capacity) {
  if (prefetchDisabled || page >= xtc->getPageCount() || prefetchState.load() != PrefetchState::Idle) return;

  if (!prefetchTask) {
    prefetchBuffer = HalMemory::allocatePsram(capacity);
    if (prefetchBuffer) {
      prefetchCapacity = capacity;
      prefetchStopped = xSemaphoreCreateBinaryStatic(&prefetchStoppedStorage);
      constexpr uint32_t stackBytes = 6144;
      const auto entry = [](void* context) { static_cast<XtcReaderActivity*>(context)->runPrefetch(); };
      if (xTaskCreate(entry, "XtcPrefetch", stackBytes, this, tskIDLE_PRIORITY + 1, &prefetchTask) != pdPASS) {
        prefetchTask = nullptr;
      }
    }
    if (!prefetchTask) {
      prefetchBuffer.reset();
      prefetchDisabled = true;
      LOG_INF("XTC_PREFETCH", "build=div33 disabled=allocation bytes=%u", static_cast<unsigned>(capacity));
      return;
    }
    LOG_INF("XTC_PREFETCH", "build=div33 reserved=%u psram_max=%u", static_cast<unsigned>(capacity),
            static_cast<unsigned>(HalMemory::getPsramHeap().largestBlockBytes));
  }

  prefetchPage = page;
  cancelPrefetch.store(false);
  prefetchState.store(PrefetchState::Pending);
  xTaskNotifyGive(prefetchTask);
}

bool XtcReaderActivity::usePrefetch(uint32_t page) {
  const auto state = prefetchState.load();
  if (state == PrefetchState::Pending) {
    cancelPrefetch.store(true);
    return false;
  }
  if (state != PrefetchState::Ready) return false;

  const bool hit = prefetchPage == page;
  if (hit) bookPageBuffer.swap(prefetchBuffer);
  prefetchState.store(PrefetchState::Idle);
  return hit;
}

void XtcReaderActivity::runPrefetch() {
  // The worker owns its own parser and never accesses the reader's file handle.
  {
    xtc::XtcParser parser;
    bool opened = false;
    bool openAttempted = false;
    while (true) {
      ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
      if (stopPrefetch.load()) break;
      const uint32_t page = prefetchPage;
      const int64_t started = esp_timer_get_time();
      size_t bytes = 0;
      if (!cancelPrefetch.load()) {
        if (!openAttempted) {
          openAttempted = true;
          opened = parser.open(bookPath.c_str(), true) == xtc::XtcError::OK;
        }
        if (opened) {
          bytes = parser.loadPage(page, prefetchBuffer.get(), prefetchCapacity, nullptr, &cancelPrefetch);
        }
      }
      const bool cancelled = cancelPrefetch.load();
      prefetchState.store(bytes != 0 && !cancelled ? PrefetchState::Ready : PrefetchState::Idle);
      LOG_DBG("XTC_PREFETCH", "build=div33 page=%lu bytes=%u cancelled=%u worker_us=%lld",
              static_cast<unsigned long>(page + 1), static_cast<unsigned>(bytes), static_cast<unsigned>(cancelled),
              static_cast<long long>(esp_timer_get_time() - started));
    }
  }
  LOG_DBG("XTC_PREFETCH", "build=div33 worker_stack_min=%u", static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
  xSemaphoreGive(prefetchStopped);
  vTaskDelete(nullptr);
}

void XtcReaderActivity::stopPrefetchWorker() {
  if (!prefetchTask) return;
  cancelPrefetch.store(true);
  stopPrefetch.store(true);
  xTaskNotifyGive(prefetchTask);
  xSemaphoreTake(prefetchStopped, portMAX_DELAY);
  prefetchTask = nullptr;
  prefetchBuffer.reset();
}
#endif

bool XtcReaderActivity::loadBook() {
  auto loadedXtc = makeUniqueNoThrow<Xtc>(bookPath, "/.crosspoint");
  if (!loadedXtc) {
    LOG_ERR("XTR", "Failed to allocate XTC object");
    return false;
  }
  if (!loadedXtc->load(true)) {
    LOG_ERR("XTR", "Failed to load XTC");
    return false;
  }
#if FREEINK_DEVICE_METALIO_EINK4_PLUS
  stopPrefetchWorker();
  stopPrefetch.store(false);
  prefetchState.store(PrefetchState::Idle);
  prefetchDisabled = false;
  bookPageBuffer.reset();
#endif
  xtc = std::move(loadedXtc);
  currentChapterValid = false;
  xtc->setupCacheDir();
  loadProgress();
  return true;
}

void XtcReaderActivity::openChapterSelection() {
#if FREEINK_DEVICE_METALIO_EINK4_PLUS
  cancelPrefetch.store(true);
#endif
  if (xtc && xtc->getChapterCount() != 0) {
    startActivityForResult(std::make_unique<XtcReaderChapterSelectionActivity>(renderer, mappedInput, xtc, currentPage),
                           [this](const ActivityResult& result) {
                             if (!result.isCancelled) {
                               currentPage = std::get<PageResult>(result.data).page;
                               requestUpdate();
                             }
                           });
  }
}

bool XtcReaderActivity::handleFormatInput() {
  if (!xtc) {
    return false;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    openChapterSelection();
    return true;
  }

  // The global frontlight panel owns the top-edge swipe.
  int x = 0;
  int y = 0;
  if (!SETTINGS.touchReaderControls || !xtc->hasChapters() || !mappedInput.wasScreenLongPress(x, y) ||
      !ReaderUtils::isInMenuTapZone(renderer.getScreenWidth(), renderer.getScreenHeight(), x, y)) {
    return false;
  }

  if (xtc->getChapterCount() == 0) return false;
  haptic_feedback::touchAction();
  openChapterSelection();
  return true;
}

void XtcReaderActivity::applyInitialOrientation() { renderer.setOrientation(GfxRenderer::Orientation::Portrait); }

void XtcReaderActivity::renderBook() {
  if (!xtc) {
    return;
  }

#if FREEINK_DEVICE_METALIO_EINK4_PLUS
  nextPrefetchCapacity = 0;
#endif
  renderPage();
  saveProgress();
#if FREEINK_DEVICE_METALIO_EINK4_PLUS
  if (nextPrefetchCapacity) schedulePrefetch(currentPage + 1, nextPrefetchCapacity);
#endif
}

XtcReaderActivity::StatusBarInfo XtcReaderActivity::getStatusBarInfo() const {
  const auto sb = SETTINGS.statusBarSpec();
  const int bookPageCount = static_cast<int>(xtc->getPageCount());
  const int bookPage = static_cast<int>(currentPage) + 1;
  std::string title = sb.titleMode == CrossPointSettings::STATUS_BAR_TITLE::BOOK_TITLE ? xtc->getTitle() : "";

  if (!xtc->hasChapters()) {
    return StatusBarInfo{bookPage, bookPageCount, std::move(title)};
  }

  if (!currentChapterValid || currentPage < currentChapter.startPage || currentPage > currentChapter.endPage) {
    currentChapterValid = xtc->findChapterForPage(currentPage, currentChapter) >= 0;
  }
  if (!currentChapterValid) {
    return StatusBarInfo{bookPage, bookPageCount, std::move(title)};
  }

  if (sb.titleMode == CrossPointSettings::STATUS_BAR_TITLE::CHAPTER_TITLE) {
    title = currentChapter.name.empty() ? tr(STR_UNNAMED) : currentChapter.name;
  }

  return StatusBarInfo{static_cast<int>(currentPage - currentChapter.startPage) + 1,
                       static_cast<int>(currentChapter.endPage - currentChapter.startPage) + 1, std::move(title)};
}

void XtcReaderActivity::renderStatusBarOverlay(GfxRenderer& renderer, const StatusBarOverlayPosition position) const {
  const auto sb = SETTINGS.statusBarSpec();
  const bool drawBottom = sb.xtcMode == CrossPointSettings::XTC_STATUS_BAR_MODE::XTC_STATUS_BAR_BOTTOM &&
                          position == StatusBarOverlayPosition::Bottom;
  const bool drawTop = sb.xtcMode == CrossPointSettings::XTC_STATUS_BAR_MODE::XTC_STATUS_BAR_TOP &&
                       position == StatusBarOverlayPosition::Top;
  if (!drawBottom && !drawTop) {
    return;
  }

  const int statusBarHeight = UITheme::getInstance().getStatusBarHeight();
  if (statusBarHeight <= 0) {
    return;
  }

  int orientedMarginTop, orientedMarginRight, orientedMarginBottom, orientedMarginLeft;
  renderer.getOrientedViewableTRBL(&orientedMarginTop, &orientedMarginRight, &orientedMarginBottom,
                                   &orientedMarginLeft);

  int clearY;
  int paddingBottom = 0;
  if (position == StatusBarOverlayPosition::Bottom) {
    clearY = renderer.getScreenHeight() - orientedMarginBottom - statusBarHeight - 4;
    if (clearY < 0) {
      clearY = 0;
    }
  } else {
    clearY = orientedMarginTop;
    paddingBottom = renderer.getScreenHeight() - statusBarHeight - orientedMarginBottom - orientedMarginTop - 4;
  }
  const int clearHeight = position == StatusBarOverlayPosition::Bottom
                              ? renderer.getScreenHeight() - orientedMarginBottom - clearY
                              : statusBarHeight + 4;
  if (clearHeight > 0) {
    renderer.fillRect(0, clearY, renderer.getScreenWidth(), clearHeight, false);
  }

  const int pageCount = static_cast<int>(xtc->getPageCount());
  const int displayPage = static_cast<int>(currentPage) + 1;
  const float progress = pageCount > 0 ? (static_cast<float>(displayPage) * 100.0f) / pageCount : 0.0f;
  const auto pageInfo = getStatusBarInfo();
  GUI.drawStatusBar(renderer, progress, pageInfo.currentPage, pageInfo.pageCount, pageInfo.title, paddingBottom);
}

void XtcReaderActivity::renderPage() {
#if FREEINK_DEVICE_METALIO_EINK4_PLUS
  const int64_t renderStarted = esp_timer_get_time();
  const unsigned renderFrequency = getCpuFrequencyMhz();
#endif
  const ReaderUtils::ReaderRefreshScope readerRefresh;
  const uint16_t pageWidth = xtc->getPageWidth();
  const uint16_t pageHeight = xtc->getPageHeight();
  const uint8_t bitDepth = xtc->getBitDepth();

  size_t pageBufferSize;
  if (bitDepth == 2) {
    pageBufferSize = static_cast<size_t>(pageWidth) * ((static_cast<size_t>(pageHeight) + 7) / 8) * 2;
  } else {
    pageBufferSize = ((pageWidth + 7) / 8) * pageHeight;
  }

#if FREEINK_DEVICE_METALIO_EINK4_PLUS
  const bool pageBufferReused = static_cast<bool>(bookPageBuffer);
  int64_t pageAllocationUs = 0;
  if (!pageBufferReused) {
    const int64_t allocationStarted = esp_timer_get_time();
    bookPageBuffer = HalMemory::allocatePsram(pageBufferSize);
    if (!bookPageBuffer) {
      prefetchDisabled = true;
      bookPageBuffer.reset(static_cast<uint8_t*>(std::malloc(pageBufferSize)));
    }
    pageAllocationUs = esp_timer_get_time() - allocationStarted;
  }
  const bool prefetchHit = usePrefetch(currentPage);
  uint8_t* const pageBuffer = bookPageBuffer.get();
#else
  uint8_t* const pageBuffer = static_cast<uint8_t*>(malloc(pageBufferSize));
#endif
  if (!pageBuffer) {
    LOG_ERR("XTR", "Failed to allocate page buffer (%lu bytes)", pageBufferSize);
    renderer.clearScreen();
    renderer.drawCenteredText(UI_12_FONT_ID, 300, tr(STR_MEMORY_ERROR), true, EpdFontFamily::BOLD);
    renderer.displayBuffer();
    return;
  }

#if FREEINK_DEVICE_METALIO_EINK4_PLUS
  xtc::PageLoadTiming loadTiming;
  const int64_t loadStarted = esp_timer_get_time();
  loadTiming.lz4 = prefetchHit;
  const size_t bytesRead = prefetchHit ? pageBufferSize : xtc->loadPage(currentPage, pageBuffer, pageBufferSize, &loadTiming);
  const int64_t loadFinished = esp_timer_get_time();
#else
  const size_t bytesRead = xtc->loadPage(currentPage, pageBuffer, pageBufferSize);
#endif
  if (bytesRead == 0) {
    LOG_ERR("XTR", "Failed to load page %lu: bufferSize=%lu bitDepth=%u error=%s", currentPage, pageBufferSize,
            bitDepth, xtc::errorToString(xtc->getLastError()));
#if !FREEINK_DEVICE_METALIO_EINK4_PLUS
    free(pageBuffer);
#endif
    renderer.clearScreen();
    renderer.drawCenteredText(UI_12_FONT_ID, 300, tr(STR_PAGE_LOAD_ERROR), true, EpdFontFamily::BOLD);
    renderer.displayBuffer();
    return;
  }

  renderer.clearScreen();

#if FREEINK_DEVICE_METALIO_EINK4_PLUS
  if (loadTiming.lz4) nextPrefetchCapacity = pageBufferSize;
  const auto statusBarMode = SETTINGS.statusBarSpec().xtcMode;
  int overlayX = 0, overlayY = 0, overlayWidth = 0, overlayHeight = 0;
  if (bitDepth != 2 && statusBarMode != CrossPointSettings::XTC_STATUS_BAR_HIDE) {
    const int statusBarHeight = UITheme::getInstance().getStatusBarHeight();
    if (statusBarHeight > 0) {
      int top, right, bottom, left;
      renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
      overlayWidth = renderer.getScreenWidth();
      overlayHeight = statusBarHeight + 4;
      overlayY = statusBarMode == CrossPointSettings::XTC_STATUS_BAR_TOP
                     ? top
                     : std::max(0, renderer.getScreenHeight() - bottom - overlayHeight);
      renderer.physicalRect(overlayX, overlayY, overlayWidth, overlayHeight);
    }
  }
#endif

#if FREEINK_DEVICE_METALIO_EINK4_PLUS
  struct PageRect {
    int left;
    int top;
    int width;
    int height;
  };
  PageRect pageRect{0, 0, pageWidth, pageHeight};
  {
    const GfxRenderer::PhysicalScope physical(renderer);
    int marginTop, marginRight, marginBottom, marginLeft;
    renderer.getOrientedViewableTRBL(&marginTop, &marginRight, &marginBottom, &marginLeft);
    int viewBottom = renderer.getScreenHeight() - marginBottom;
    if (overlayHeight > 0) {
      if (statusBarMode == CrossPointSettings::XTC_STATUS_BAR_TOP) {
        marginTop = std::max(marginTop, overlayY + overlayHeight);
      } else {
        viewBottom = std::min(viewBottom, overlayY);
      }
    }
    const int screenWidth = renderer.getScreenWidth() - marginLeft - marginRight;
    const int screenHeight = viewBottom - marginTop;
    if (pageWidth > 0 && pageHeight > 0 && pageWidth <= screenWidth && pageHeight <= screenHeight) {
      const int width = std::min(screenWidth, screenHeight * pageWidth / pageHeight);
      const int height = std::min(screenHeight, screenWidth * pageHeight / pageWidth);
      if (width > pageWidth || height > pageHeight) {
        pageRect = {marginLeft + (screenWidth - width) / 2, marginTop + (screenHeight - height) / 2, width, height};
      }
    }
  }
#endif

#if FREEINK_DEVICE_METALIO_EINK4_PLUS
  const auto reportTiming = [&](const char* path, bool cleanup, int64_t prepUs, int64_t updateUs, int64_t end) {
    const auto [left, top, width, height] = pageRect;
    LOG_INF("XTC_TIMING",
            "build=div33 page=%lu bits=%u compression=%s size=%ux%u output=%dx%d enlarged=%u path=%s "
            "cleanup_page=%u load_us=%lld lz4_us=%lld prep_us=%lld update_us=%lld total_us=%lld prefetch_hit=%u",
            static_cast<unsigned long>(currentPage + 1), static_cast<unsigned>(bitDepth),
            loadTiming.lz4 ? "lz4" : "none", static_cast<unsigned>(pageWidth), static_cast<unsigned>(pageHeight),
            width, height, static_cast<unsigned>(width > pageWidth || height > pageHeight), path,
            static_cast<unsigned>(cleanup), static_cast<long long>(loadFinished - loadStarted),
            static_cast<long long>(loadTiming.lz4Us), static_cast<long long>(prepUs),
            static_cast<long long>(updateUs), static_cast<long long>(end - renderStarted),
            static_cast<unsigned>(prefetchHit));
    if (loadTiming.lz4 && !prefetchHit) {
      LOG_INF("XTC_LZ4_STAGES", "build=div33 page=%lu sd_us=%lld compute_us=%lld",
              static_cast<unsigned long>(currentPage + 1), static_cast<long long>(loadTiming.lz4ReadUs),
              static_cast<long long>(loadTiming.lz4Us - loadTiming.lz4ReadUs));
    }
    LOG_INF("XTC_BUFFER", "build=div33 page=%lu reused=%u bytes=%lu alloc_us=%lld",
            static_cast<unsigned long>(currentPage + 1), static_cast<unsigned>(pageBufferReused),
            static_cast<unsigned long>(pageBufferSize), static_cast<long long>(pageAllocationUs));
    LOG_INF("CPU_CLOCK", "build=div33 phase=render page=%lu start_mhz=%u",
            static_cast<unsigned long>(currentPage + 1), renderFrequency);
  };
#endif

  const auto drawPage = [&](const auto& shouldDraw, bool color) {
    const GfxRenderer::PhysicalScope physical(renderer);
#if FREEINK_DEVICE_METALIO_EINK4_PLUS
    const auto [left, top, width, height] = pageRect;
    if (width > pageWidth || height > pageHeight) {
      // Nearest-neighbor sampling with integer accumulators avoids an enlarged buffer.
      int sourceY = 0;
      int yRemainder = 0;
      for (int y = 0; y < height; ++y) {
        int sourceX = 0;
        int xRemainder = 0;
        for (int x = 0; x < width; ++x) {
          if (shouldDraw(sourceX, sourceY)) {
            renderer.drawPixel(left + x, top + y, color);
          }
          xRemainder += pageWidth;
          if (xRemainder >= width) {
            xRemainder -= width;
            ++sourceX;
          }
        }
        yRemainder += pageHeight;
        if (yRemainder >= height) {
          yRemainder -= height;
          ++sourceY;
        }
      }
      return;
    }
#endif
    for (uint16_t y = 0; y < pageHeight; ++y) {
      for (uint16_t x = 0; x < pageWidth; ++x) {
        if (shouldDraw(x, y)) {
          renderer.drawPixel(x, y, color);
        }
      }
    }
  };

  if (bitDepth == 2) {
    const GfxRenderer::PhysicalScope physical(renderer);
    const size_t planeSize = static_cast<size_t>(pageWidth) * ((static_cast<size_t>(pageHeight) + 7) / 8);
    const uint8_t* plane1 = pageBuffer;
    const uint8_t* plane2 = pageBuffer + planeSize;
    const size_t colBytes = (pageHeight + 7) / 8;

    auto getPixelValue = [&](uint16_t x, uint16_t y) -> uint8_t {
      const size_t colIndex = pageWidth - 1 - x;
      const size_t byteInCol = y / 8;
      const size_t bitInByte = 7 - (y % 8);
      const size_t byteOffset = colIndex * colBytes + byteInCol;
      const uint8_t bit1 = (plane1[byteOffset] >> bitInByte) & 1;
      const uint8_t bit2 = (plane2[byteOffset] >> bitInByte) & 1;
      return (bit1 << 1) | bit2;
    };

    const auto drawBase = [&] { drawPage([&](uint16_t x, uint16_t y) { return getPixelValue(x, y) >= 1; }, true); };
#if FREEINK_DEVICE_METALIO_EINK4_PLUS
    uint8_t* const frame = renderer.getFrameBuffer();
    const auto clip = renderer.getClipRect();
    const bool portraitFrame = frame && renderer.getWriteTarget() == frame &&
                               renderer.getOrientation() == GfxRenderer::Portrait &&
                               renderer.getBufferSize() ==
                                   static_cast<size_t>(renderer.getDisplayWidthBytes()) * renderer.getDisplayHeight();
    const bool packed = portraitFrame && planeSize == renderer.getBufferSize() &&
                        pageWidth == renderer.getDisplayHeight() && pageHeight == renderer.getDisplayWidth() &&
                        pageHeight % 8 == 0 && colBytes == renderer.getDisplayWidthBytes() && clip[0] == 0 &&
                        clip[1] == 0 && clip[2] >= pageWidth && clip[3] >= pageHeight;
    const auto [left, top, width, height] = pageRect;
    const bool scaled = portraitFrame && (width > pageWidth || height > pageHeight) && left >= 0 && top >= 0 &&
                        left + width <= renderer.getDisplayHeight() && top + height <= renderer.getDisplayWidth() &&
                        left >= clip[0] && top >= clip[1] && left + width <= clip[0] + clip[2] &&
                        top + height <= clip[1] + clip[3];
    // In portrait, logical (x,y) maps to physical (y, panelHeight-1-x).
    // A native-size XTCH column is therefore one framebuffer row, MSB first.
    const auto drawPacked = [&](const auto& combine) {
      for (size_t i = 0; i < planeSize; ++i) {
        frame[i] = combine(plane1[i], plane2[i]);
      }
    };
    const auto drawScaled = [&](const auto& combine, uint8_t background) {
      renderer.clearScreen(background);
      const size_t stride = renderer.getDisplayWidthBytes();
      const int rowStart = renderer.getDisplayHeight() - 1 - left;
      int firstX = 0;
      for (int sourceX = 0; sourceX < pageWidth; ++sourceX) {
        const size_t colOffset = (pageWidth - 1 - sourceX) * colBytes;
        uint8_t* const out = frame + static_cast<size_t>(rowStart - firstX) * stride;
        int sourceY = 0;
        int yRemainder = 0;
        int y = top;
        uint8_t bits = 0;
        int sourceByteIndex = -1;
        uint8_t source = 0;
        for (; y < top + height; ++y) {
          const int nextByteIndex = sourceY / 8;
          if (nextByteIndex != sourceByteIndex) {
            sourceByteIndex = nextByteIndex;
            const size_t offset = colOffset + sourceByteIndex;
            source = combine(plane1[offset], plane2[offset]) ^ background;
          }
          bits |= static_cast<uint8_t>(((source >> (7 - (sourceY & 7))) & 1) << (7 - (y & 7)));
          if ((y & 7) == 7) {
            out[y / 8] ^= bits;
            bits = 0;
          }
          yRemainder += pageHeight;
          if (yRemainder >= height) {
            yRemainder -= height;
            ++sourceY;
          }
        }
        if (y & 7) out[y / 8] ^= bits;
        // floor(x * pageWidth / width) selects this source column until nextX.
        const int nextX = ((sourceX + 1) * width + pageWidth - 1) / pageWidth;
        for (int x = firstX + 1; x < nextX; ++x) {
          std::memcpy(frame + static_cast<size_t>(rowStart - x) * stride, out, stride);
        }
        firstX = nextX;
      }
    };
    const auto drawPackedBase = [&] {
      const auto combine = [](uint8_t high, uint8_t low) { return static_cast<uint8_t>(~(high | low)); };
      if (packed) {
        drawPacked(combine);
      } else {
        drawScaled(combine, 0xFF);
      }
    };
    const size_t frameBytes = renderer.getBufferSize();
    auto grayPlanes = scaled && renderer.canWriteFrameBufferDirectly()
                          ? HalMemory::allocatePsram(frameBytes * 2)
                          : HalMemory::PsramBuffer{};
    uint8_t* const lsb = grayPlanes.get();
    uint8_t* const msb = lsb ? lsb + frameBytes : nullptr;
    if (lsb) {
      std::memset(lsb, 0, frameBytes * 2);
      // The main framebuffer is already white. Keep it as the BW baseline
      // while sorting each sampled pair of source bits into all three masks.
      const size_t stride = renderer.getDisplayWidthBytes();
      const int rowStart = renderer.getDisplayHeight() - 1 - left;
      int firstX = 0;
      for (int sourceX = 0; sourceX < pageWidth; ++sourceX) {
        const size_t colOffset = (pageWidth - 1 - sourceX) * colBytes;
        const size_t row = static_cast<size_t>(rowStart - firstX) * stride;
        int sourceY = 0;
        int remainder = 0;
        int sourceByte = -1;
        uint8_t high = 0, low = 0;
        uint8_t highBits = 0, lowBits = 0;
        for (int y = top; y < top + height; ++y) {
          const int nextByte = sourceY / 8;
          if (nextByte != sourceByte) {
            sourceByte = nextByte;
            high = plane1[colOffset + sourceByte];
            low = plane2[colOffset + sourceByte];
          }
          const int inputShift = 7 - (sourceY & 7);
          const int outputShift = 7 - (y & 7);
          highBits |= ((high >> inputShift) & 1) << outputShift;
          lowBits |= ((low >> inputShift) & 1) << outputShift;
          if ((y & 7) == 7 || y + 1 == top + height) {
            const size_t at = row + y / 8;
            frame[at] = static_cast<uint8_t>(~(highBits | lowBits));
            lsb[at] = static_cast<uint8_t>(~highBits & lowBits);
            msb[at] = static_cast<uint8_t>(highBits ^ lowBits);
            highBits = lowBits = 0;
          }
          remainder += pageHeight;
          if (remainder >= height) {
            remainder -= height;
            ++sourceY;
          }
        }
        const int nextX = ((sourceX + 1) * width + pageWidth - 1) / pageWidth;
        for (int x = firstX + 1; x < nextX; ++x) {
          const size_t dst = static_cast<size_t>(rowStart - x) * stride;
          std::memcpy(frame + dst, frame + row, stride);
          std::memcpy(lsb + dst, lsb + row, stride);
          std::memcpy(msb + dst, msb + row, stride);
        }
        firstX = nextX;
      }
    } else if (packed || scaled) {
      drawPackedBase();
    } else
#endif
    {
      drawBase();
    }

    const bool periodicCleanup = pagesUntilFullRefresh <= 1;
#if FREEINK_DEVICE_METALIO_EINK4_PLUS
    const int64_t baseStarted = esp_timer_get_time();
#endif
    if (periodicCleanup) {
      // Periodic ghost cleanup: scrub via the normal path, then run the
      // settle flavor of the grayscale base pass (DTM planes are equal after
      // the display sync, so only the gentle reinforcement cells fire).
      // Combined-base panels (Paper Mono) instead defer the base so the gray
      // planes below join it in one waveform.
      if (renderer.grayscaleCapabilities().base == HalDisplay::GrayscaleBase::Combined) {
        renderer.displayGrayscaleBase(HalDisplay::HALF_REFRESH);
      } else {
        renderer.displayBuffer(HalDisplay::HALF_REFRESH);
        renderer.preconditionGrayscale();
      }
      pagesUntilFullRefresh = SETTINGS.getRefreshFrequency();
    } else {
      renderer.displayGrayscaleBase(HalDisplay::FAST_REFRESH);
      pagesUntilFullRefresh--;
    }
#if FREEINK_DEVICE_METALIO_EINK4_PLUS
    const int64_t baseFinished = esp_timer_get_time();
    const bool bwStored = !lsb && !packed && renderer.storeBwBuffer();
    const int64_t snapshotFinished = esp_timer_get_time();
#endif

#if FREEINK_DEVICE_METALIO_EINK4_PLUS
    if (!lsb && packed) {
      drawPacked([](uint8_t high, uint8_t low) { return static_cast<uint8_t>(~high & low); });
    } else if (!lsb && scaled) {
      drawScaled([](uint8_t high, uint8_t low) { return static_cast<uint8_t>(~high & low); }, 0x00);
    } else if (!lsb)
#endif
    {
      renderer.clearScreen(0x00);
      drawPage([&](uint16_t x, uint16_t y) { return getPixelValue(x, y) == 1; }, false);
    }
#if FREEINK_DEVICE_METALIO_EINK4_PLUS
    const int64_t lsbDrawFinished = esp_timer_get_time();
    renderer.copyGrayscaleLsbBuffers(lsb);
#else
    renderer.copyGrayscaleLsbBuffers();
#endif

#if FREEINK_DEVICE_METALIO_EINK4_PLUS
    const int64_t lsbCopyFinished = esp_timer_get_time();
    if (!msb && packed) {
      drawPacked([](uint8_t high, uint8_t low) { return static_cast<uint8_t>(high ^ low); });
    } else if (!msb && scaled) {
      drawScaled([](uint8_t high, uint8_t low) { return static_cast<uint8_t>(high ^ low); }, 0x00);
    } else if (!msb)
#endif
    {
      renderer.clearScreen(0x00);
      drawPage(
          [&](uint16_t x, uint16_t y) {
            const uint8_t value = getPixelValue(x, y);
            return value == 1 || value == 2;
          },
          false);
    }
#if FREEINK_DEVICE_METALIO_EINK4_PLUS
    const int64_t msbDrawFinished = esp_timer_get_time();
    renderer.copyGrayscaleMsbBuffers(msb);
#else
    renderer.copyGrayscaleMsbBuffers();
#endif

#if FREEINK_DEVICE_METALIO_EINK4_PLUS
    const int64_t grayStarted = esp_timer_get_time();
#endif
    renderer.displayGrayBuffer();
#if FREEINK_DEVICE_METALIO_EINK4_PLUS
    const int64_t grayFinished = esp_timer_get_time();
#endif

#if FREEINK_DEVICE_METALIO_EINK4_PLUS
    if (lsb) {
      renderer.cleanupGrayscaleWithFrameBuffer();
    } else if (bwStored) {
      renderer.restoreBwBuffer();
    } else if (packed || scaled) {
      drawPackedBase();
      renderer.cleanupGrayscaleWithFrameBuffer();
    } else
#endif
    {
      renderer.clearScreen();
      drawBase();
      renderer.cleanupGrayscaleWithFrameBuffer();
    }

#if !FREEINK_DEVICE_METALIO_EINK4_PLUS
    free(pageBuffer);
#endif

#if FREEINK_DEVICE_METALIO_EINK4_PLUS
    const int64_t renderFinished = esp_timer_get_time();
    reportTiming(lsb ? "scaled_fused" : packed ? "packed" : scaled ? "scaled" : "pixel", periodicCleanup,
                 baseStarted - loadFinished + grayStarted - baseFinished,
                 baseFinished - baseStarted + grayFinished - grayStarted, renderFinished);
    LOG_INF("XTCH_STAGES",
            "build=div33 page=%lu bw_ms=%lld snapshot_ms=%lld lsb_ms=%lld msb_ms=%lld plane_copy_ms=%lld",
            static_cast<unsigned long>(currentPage + 1),
            static_cast<long long>((baseStarted - loadFinished) / 1000),
            static_cast<long long>((snapshotFinished - baseFinished) / 1000),
            static_cast<long long>((lsbDrawFinished - snapshotFinished) / 1000),
            static_cast<long long>((msbDrawFinished - lsbCopyFinished) / 1000),
            static_cast<long long>((lsbCopyFinished - lsbDrawFinished + grayStarted - msbDrawFinished) / 1000));
    LOG_INF("XTCH_TIMING",
            "page=%lu size=%ux%u cleanup_page=%u load_ms=%lld prep_ms=%lld base_ms=%lld gray_ms=%lld "
            "restore_ms=%lld total_ms=%lld bw_copy=%u packed=%u scaled=%u",
            static_cast<unsigned long>(currentPage + 1), static_cast<unsigned>(pageWidth),
            static_cast<unsigned>(pageHeight), static_cast<unsigned>(periodicCleanup),
            static_cast<long long>((loadFinished - loadStarted) / 1000),
            static_cast<long long>((baseStarted - loadFinished + grayStarted - baseFinished) / 1000),
            static_cast<long long>((baseFinished - baseStarted) / 1000),
            static_cast<long long>((grayFinished - grayStarted) / 1000),
            static_cast<long long>((renderFinished - grayFinished) / 1000),
            static_cast<long long>((renderFinished - renderStarted) / 1000), static_cast<unsigned>(bwStored),
            static_cast<unsigned>(packed), static_cast<unsigned>(scaled));
#endif
    LOG_DBG("XTR", "Rendered page %lu/%lu (2-bit grayscale)", currentPage + 1, xtc->getPageCount());
    markPageRendered();
    return;
  }
  const size_t srcRowBytes = (pageWidth + 7) / 8;
#if FREEINK_DEVICE_METALIO_EINK4_PLUS
  const auto [left, top, width, height] = pageRect;
  const auto clip = [&] {
    const GfxRenderer::PhysicalScope physical(renderer);
    return renderer.getClipRect();
  }();
  const bool monoDirect = pageWidth > 0 && pageHeight > 0 && renderer.canWriteFrameBufferDirectly() &&
                          renderer.getOrientation() == GfxRenderer::Portrait &&
                          left >= 0 && top >= 0 && left + width <= renderer.getDisplayHeight() &&
                          top + height <= renderer.getDisplayWidth() && left >= clip[0] && top >= clip[1] &&
                          left + width <= clip[0] + clip[2] && top + height <= clip[1] + clip[3];
  const bool monoTiled = monoDirect && width == pageWidth && height == pageHeight && top % 8 == 0 &&
                         height % 8 == 0;
  const int64_t monoDrawStarted = esp_timer_get_time();
  if (monoTiled) {
    const size_t stride = renderer.getDisplayWidthBytes();
    const int firstRow = renderer.getDisplayHeight() - 1 - left;
    uint8_t* const frame = renderer.getFrameBuffer();
    // Each input byte holds eight horizontal pixels. Transpose eight rows
    // so each output byte holds eight vertical pixels, MSB first.
    for (int y = 0; y < height; y += 8) {
      const uint8_t* input = pageBuffer + static_cast<size_t>(y) * srcRowBytes;
      const size_t outputByte = (top + y) / 8;
      for (int x = 0; x < width; x += 8, ++input) {
        uint64_t tile = 0;
        for (int row = 0; row < 8; ++row) {
          tile = (tile << 8) | input[row * srcRowBytes];
        }
        uint64_t swap = (tile ^ (tile >> 7)) & 0x00aa00aa00aa00aaULL;
        tile ^= swap ^ (swap << 7);
        swap = (tile ^ (tile >> 14)) & 0x0000cccc0000ccccULL;
        tile ^= swap ^ (swap << 14);
        swap = (tile ^ (tile >> 28)) & 0x00000000f0f0f0f0ULL;
        tile ^= swap ^ (swap << 28);
        const int columns = std::min(8, width - x);
        for (int column = 0; column < columns; ++column) {
          frame[static_cast<size_t>(firstRow - x - column) * stride + outputByte] =
              static_cast<uint8_t>(tile >> (56 - 8 * column));
        }
      }
    }
  } else if (monoDirect) {
    // In portrait, logical x selects a physical row and logical y selects a bit within it.
    const size_t stride = renderer.getDisplayWidthBytes();
    const int panelHeight = renderer.getDisplayHeight();
    const size_t firstByte = top / 8;
    const size_t byteCount = (top + height - 1) / 8 - firstByte + 1;
    uint8_t* const frame = renderer.getFrameBuffer();
    int firstX = 0;
    for (int sourceX = 0; sourceX < pageWidth; ++sourceX) {
      const int nextX = ((sourceX + 1) * width + pageWidth - 1) / pageWidth;
      uint8_t* const out = frame + static_cast<size_t>(panelHeight - 1 - left - firstX) * stride;
      const uint8_t sourceMask = 0x80u >> (sourceX & 7);
      const uint8_t* source = pageBuffer + sourceX / 8;
      int yRemainder = 0;
      uint8_t ink = 0;
      for (int y = top; y < top + height; ++y) {
        if ((*source & sourceMask) == 0) ink |= 0x80u >> (y & 7);
        if ((y & 7) == 7 || y + 1 == top + height) {
          out[y / 8] &= static_cast<uint8_t>(~ink);
          ink = 0;
        }
        yRemainder += pageHeight;
        if (yRemainder >= height) {
          yRemainder -= height;
          if (y + 1 < top + height) source += srcRowBytes;
        }
      }
      for (int x = firstX + 1; x < nextX; ++x) {
        std::memcpy(frame + static_cast<size_t>(panelHeight - 1 - left - x) * stride + firstByte,
                    out + firstByte, byteCount);
      }
      firstX = nextX;
    }
  } else
#endif
  {
    drawPage(
        [&](uint16_t x, uint16_t y) {
          const size_t srcByte = static_cast<size_t>(y) * srcRowBytes + x / 8;
          const size_t srcBit = 7 - (x % 8);
          return !((pageBuffer[srcByte] >> srcBit) & 1);
        },
        true);
  }

#if FREEINK_DEVICE_METALIO_EINK4_PLUS
  const int64_t monoDrawFinished = esp_timer_get_time();
#endif
#if !FREEINK_DEVICE_METALIO_EINK4_PLUS
  free(pageBuffer);
#endif
#if FREEINK_DEVICE_METALIO_EINK4_PLUS
  const int64_t overlayStarted = esp_timer_get_time();
#endif

  if (SETTINGS.statusBarSpec().xtcMode == CrossPointSettings::XTC_STATUS_BAR_MODE::XTC_STATUS_BAR_TOP) {
    renderStatusBarOverlay(renderer, StatusBarOverlayPosition::Top);
  } else {
    renderStatusBarOverlay(renderer, StatusBarOverlayPosition::Bottom);
  }

#if FREEINK_DEVICE_METALIO_EINK4_PLUS
  const bool periodicCleanup = pagesUntilFullRefresh <= 1;
  const int64_t displayStarted = esp_timer_get_time();
#endif
  ReaderUtils::displayWithRefreshCycle(renderer, pagesUntilFullRefresh);
#if FREEINK_DEVICE_METALIO_EINK4_PLUS
  const int64_t renderFinished = esp_timer_get_time();
  reportTiming(monoTiled ? "mono_tile" : monoDirect ? "mono_direct" : "pixel", periodicCleanup,
               displayStarted - loadFinished, renderFinished - displayStarted, renderFinished);
  LOG_INF("XTC_MONO_STAGES", "build=div33 page=%lu draw_us=%lld overlay_us=%lld",
          static_cast<unsigned long>(currentPage + 1),
          static_cast<long long>(monoDrawFinished - monoDrawStarted),
          static_cast<long long>(displayStarted - overlayStarted));
#endif

  LOG_DBG("XTR", "Rendered page %lu/%lu (%u-bit)", currentPage + 1, xtc->getPageCount(), bitDepth);
  markPageRendered();
}

bool XtcReaderActivity::pageTurn(bool isForward) {
  if (!xtc) return false;
  if (isForward) {
    if (currentPage < xtc->getPageCount()) {
      currentPage++;
      return true;
    }
  } else {
    if (currentPage > 0) {
      currentPage--;
      return true;
    }
  }
  return false;
}

bool XtcReaderActivity::skipPages(int amount) {
  if (!xtc) return false;
  int newPage = static_cast<int>(currentPage) + amount;
  if (newPage < 0) newPage = 0;
  if (newPage > static_cast<int>(xtc->getPageCount())) newPage = static_cast<int>(xtc->getPageCount());
  if (newPage != static_cast<int>(currentPage)) {
    currentPage = static_cast<uint32_t>(newPage);
    return true;
  }
  return false;
}

bool XtcReaderActivity::isAtEndOfBook() const { return xtc && currentPage >= xtc->getPageCount(); }

void XtcReaderActivity::onReturnFromEndOfBook() {
  if (xtc && xtc->getPageCount() > 0) {
    currentPage = xtc->getPageCount() - 1;
  } else {
    currentPage = 0;
  }
}

void XtcReaderActivity::saveProgress() const {
  if (!xtc) return;
  uint8_t data[4];
  data[0] = currentPage & 0xFF;
  data[1] = (currentPage >> 8) & 0xFF;
  data[2] = (currentPage >> 16) & 0xFF;
  data[3] = (currentPage >> 24) & 0xFF;
  if (!ProgressFile::writeAtomic(xtc->getCachePath(), data, sizeof(data))) {
    LOG_ERR("XTC", "Failed to save progress: page %lu", currentPage);
  }
}

void XtcReaderActivity::loadProgress() {
  if (!xtc) return;
  HalFile f;
  if (Storage.openFileForRead("XTC", xtc->getCachePath() + "/progress.bin", f)) {
    uint8_t data[4];
    if (f.read(data, 4) == 4) {
      currentPage = data[0] | (data[1] << 8) | (data[2] << 16) | (data[3] << 24);
      if (currentPage >= xtc->getPageCount() && xtc->getPageCount() > 0) {
        currentPage = xtc->getPageCount() - 1;
      }
      LOG_DBG("XTC", "Loaded progress: page %lu/%lu", currentPage + 1, xtc->getPageCount());
    }
  }
}

ScreenshotInfo XtcReaderActivity::getScreenshotInfo() const {
  ScreenshotInfo info;
  info.readerType = ScreenshotInfo::ReaderType::Xtc;
  if (xtc) {
    const std::string t = xtc->getTitle();
    snprintf(info.title, sizeof(info.title), "%s", t.c_str());
    const uint32_t pageCount = xtc->getPageCount();
    info.totalPages = pageCount;
    uint32_t clampedPage = (pageCount > 0 && currentPage >= pageCount) ? pageCount - 1 : currentPage;
    info.progressPercent = pageCount > 0 ? xtc->calculateProgress(clampedPage) : 0;
    // XTC progress already counts the visible page as read.
    info.endProgressPercent = info.progressPercent;
    info.currentPage = static_cast<int>(clampedPage) + 1;
  } else {
    info.currentPage = currentPage + 1;
  }
  return info;
}
