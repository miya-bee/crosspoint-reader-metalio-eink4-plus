/**
 * XtcParser.h
 *
 * XTC file parsing and page data extraction
 * XTC ebook support for CrossPoint Reader
 */

#pragma once

#include <HalStorage.h>

#include <atomic>
#include <functional>
#include <memory>
#include <string>

#include "XtcTypes.h"

namespace xtc {

/**
 * XTC File Parser
 *
 * Reads XTC files from SD card and extracts page data.
 * Designed for ESP32-C3's limited RAM (~380KB) using streaming.
 *
 * Reader sessions keep the source open; other callers may defer opening it
 * until they need page or chapter data.
 */
struct PageLoadTiming {
  bool lz4 = false;
  int64_t lz4Us = 0;
  int64_t lz4ReadUs = 0;
};

class XtcParser {
 public:
  XtcParser();
  ~XtcParser();

  // File open/close
  XtcError open(const char* filepath, bool keepOpen = false);
  void close();

  // Header information access
  uint16_t getPageCount() const { return m_header.pageCount; }
  uint16_t getWidth() const { return m_defaultWidth; }
  uint16_t getHeight() const { return m_defaultHeight; }
  bool usesRightToLeftPageTurns() const {
    return m_header.readDirection == READ_DIRECTION_RIGHT_TO_LEFT ||
           m_header.readDirection == READ_DIRECTION_TOP_TO_BOTTOM;
  }
  uint8_t getBitDepth() const { return m_bitDepth; }  // 1 = XTC/XTG, 2 = XTCH/XTH

  // Page information
  bool getPageInfo(uint32_t pageIndex, PageInfo& info);

  /**
   * Load a 1-bit or 2-bit page bitmap, decoding LZ4 when needed.
   *
   * @param pageIndex Page index (0-based)
   * @param buffer Output buffer (caller allocated)
   * @param bufferSize Buffer size
   * @return Number of bytes read on success, 0 on failure
   */
  // A cancellation flag selects speculative LZ4-only reads.
  size_t loadPage(uint32_t pageIndex, uint8_t* buffer, size_t bufferSize, PageLoadTiming* timing = nullptr,
                  const std::atomic<bool>* cancelPrefetch = nullptr);

  /**
   * Streaming page load
   * Memory-efficient method that reads uncompressed page data in chunks.
   *
   * @param pageIndex Page index
   * @param callback Callback function to receive data chunks
   * @param chunkSize Chunk size (default: 1024 bytes)
   * @return Error code
   */
  XtcError loadPageStreaming(uint32_t pageIndex,
                             std::function<void(const uint8_t* data, size_t size, size_t offset)> callback,
                             size_t chunkSize = 1024);

  // Get title/author from metadata
  const std::string& getTitle() const { return m_title; }
  const std::string& getAuthor() const { return m_author; }

  bool hasChapters() const { return m_hasChapters; }
  uint16_t getChapterCount();
  bool getChapter(uint16_t index, ChapterInfo& chapter);
  int findChapterForPage(uint32_t page, ChapterInfo& chapter);

  // Error information
  XtcError getLastError() const { return m_lastError; }

 private:
  static constexpr uint8_t READ_DIRECTION_RIGHT_TO_LEFT = 1;
  static constexpr uint8_t READ_DIRECTION_TOP_TO_BOTTOM = 2;

  HalFile m_file;
  std::string m_filepath;
  bool m_isOpen;
  XtcHeader m_header;
  std::string m_title;
  std::string m_author;
  uint16_t m_defaultWidth;
  uint16_t m_defaultHeight;
  uint8_t m_bitDepth;  // 1 = XTC/XTG (1-bit), 2 = XTCH/XTH (2-bit)
  bool m_hasChapters;
  bool m_chaptersLoaded;
  uint64_t m_chapterOffset = 0;
  uint16_t m_chapterSlots = 0;
  uint16_t m_chapterCount = 0;
  uint16_t m_chapterCursorSlot = 0;
  uint16_t m_chapterCursorIndex = 0;
  XtcError m_lastError;

  // Internal helper functions
  XtcError readHeader();
  XtcError readFirstPageInfo();
  XtcError readTitle();
  XtcError readAuthor();
  enum class ChapterRecord { Valid, Skip, End };
  void loadChapterIndex();
  ChapterRecord readChapterRecord(uint16_t slot, ChapterInfo* chapter, bool includeName = true);
  bool readPageTableEntry(uint32_t pageIndex, PageInfo& info);

  // File handle management
  bool ensureFileOpen();
  void closeFile();
};

}  // namespace xtc
