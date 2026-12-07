/**
 * XtcParser.cpp
 *
 * XTC file parsing implementation
 * XTC ebook support for CrossPoint Reader
 */

#include "XtcParser.h"

#include <FsHelpers.h>
#include <HalStorage.h>
#include <Logging.h>
#include <esp_timer.h>

#include <algorithm>
#include <cstring>

namespace xtc {
namespace {

// Keep compressed input bounded by the page payload and read ahead for SD I/O.
class Lz4PageInput {
 public:
  Lz4PageInput(HalFile& file, size_t size, int64_t* readUs, const std::atomic<bool>* cancel)
      : file(file), readUs(readUs), cancel(cancel), unread(size) {}

  size_t remaining() const { return unread + available; }

  bool readByte(uint8_t& byte) { return read(&byte, 1); }

  bool read(uint8_t* output, size_t count) {
    if (count > remaining()) {
      return false;
    }
    while (count != 0) {
      if (available == 0) {
        if (!cancel && count >= sizeof(buffer)) {
          const bool complete = readFromFile(output, count);
          unread -= count;
          return complete;
        }
        available = std::min(unread, sizeof(buffer));
        if (!readFromFile(buffer, available)) {
          return false;
        }
        unread -= available;
        position = 0;
      }
      const size_t copied = std::min(count, available);
      memcpy(output, buffer + position, copied);
      output += copied;
      position += copied;
      available -= copied;
      count -= copied;
    }
    return true;
  }

  bool readLength(size_t& length, size_t limit) {
    if (length > limit) {
      return false;
    }
    if (length != 15) {
      return true;
    }
    uint8_t extension;
    do {
      if (!readByte(extension) || extension > limit - length) {
        return false;
      }
      length += extension;
    } while (extension == 255);
    return true;
  }

 private:
  bool readFromFile(uint8_t* output, size_t count) {
    if (cancel && cancel->load()) return false;
    const int64_t started = readUs ? esp_timer_get_time() : 0;
    const bool complete = static_cast<size_t>(file.read(output, count)) == count;
    if (readUs) *readUs += esp_timer_get_time() - started;
    return complete;
  }

  HalFile& file;
  int64_t* readUs;
  const std::atomic<bool>* cancel;
  size_t unread;
  size_t position = 0;
  size_t available = 0;
  uint8_t buffer[1024];
};

void copyLz4Match(uint8_t* destination, size_t offset, size_t count) {
  if (offset == 1) {
    std::memset(destination, destination[-1], count);
    return;
  }
  if (count <= offset) {
    std::memcpy(destination, destination - offset, count);
    return;
  }

  // Seed one period, then copy from the bytes already produced. Each copy
  // reads at most the generated prefix, so its source and destination never overlap.
  std::memcpy(destination, destination - offset, offset);
  size_t copied = offset;
  while (copied < count) {
    const size_t chunk = std::min(copied, count - copied);
    std::memcpy(destination + copied, destination, chunk);
    copied += chunk;
  }
}

bool decodeLz4Page(HalFile& file, size_t storedSize, uint8_t* output, size_t bitmapSize, int64_t* readUs,
                   const std::atomic<bool>* cancel) {
  Lz4PageInput input(file, storedSize, readUs, cancel);
  size_t written = 0;
  while (input.remaining() != 0) {
    uint8_t token;
    if (!input.readByte(token)) {
      return false;
    }
    size_t literals = token >> 4;
    if (!input.readLength(literals, bitmapSize - written) || !input.read(output + written, literals)) {
      return false;
    }
    written += literals;
    if (input.remaining() == 0) {
      return written == bitmapSize;
    }

    uint8_t offsetBytes[2];
    if (!input.read(offsetBytes, sizeof(offsetBytes))) {
      return false;
    }
    const size_t offset = offsetBytes[0] | (static_cast<size_t>(offsetBytes[1]) << 8);
    constexpr size_t minMatch = 4;
    size_t match = token & 0x0F;
    if (offset == 0 || offset > written || bitmapSize - written < minMatch ||
        !input.readLength(match, bitmapSize - written - minMatch)) {
      return false;
    }
    const size_t count = match + minMatch;
    copyLz4Match(output + written, offset, count);
    written += count;
  }
  return false;
}

}  // namespace

XtcParser::XtcParser()
    : m_isOpen(false),
      m_defaultWidth(DISPLAY_WIDTH),
      m_defaultHeight(DISPLAY_HEIGHT),
      m_bitDepth(1),
      m_hasChapters(false),
      m_chaptersLoaded(false),
      m_lastError(XtcError::OK) {
  memset(&m_header, 0, sizeof(m_header));
}

XtcParser::~XtcParser() { close(); }

XtcError XtcParser::open(const char* filepath, bool keepOpen) {
  // Close if already open
  if (m_isOpen) {
    close();
  }

  m_filepath = filepath;

  // Open file
  if (!Storage.openFileForRead("XTC", filepath, m_file)) {
    m_lastError = XtcError::FILE_NOT_FOUND;
    return m_lastError;
  }

  // Read header
  m_lastError = readHeader();
  if (m_lastError != XtcError::OK) {
    LOG_DBG("XTC", "Failed to read header: %s", errorToString(m_lastError));
    // Explicit close() required: member variable persists beyond function scope
    m_file.close();
    return m_lastError;
  }

  // Read title & author if available
  if (m_header.hasMetadata) {
    m_lastError = readTitle();
    if (m_lastError != XtcError::OK) {
      LOG_DBG("XTC", "Failed to read title: %s", errorToString(m_lastError));
      // Explicit close() required: member variable persists beyond function scope
      m_file.close();
      return m_lastError;
    }
    m_lastError = readAuthor();
    if (m_lastError != XtcError::OK) {
      LOG_DBG("XTC", "Failed to read author: %s", errorToString(m_lastError));
      // Explicit close() required: member variable persists beyond function scope
      m_file.close();
      return m_lastError;
    }
    // Trim excess capacity from metadata strings
    m_title.shrink_to_fit();
    m_author.shrink_to_fit();
  }

  // Read first page info for default dimensions (no bulk page table allocation)
  m_lastError = readFirstPageInfo();
  if (m_lastError != XtcError::OK) {
    LOG_DBG("XTC", "Failed to read first page info: %s", errorToString(m_lastError));
    // Explicit close() required: member variable persists beyond function scope
    m_file.close();
    return m_lastError;
  }

  // Defer chapter parsing until actually needed (lazy load).
  // Chapter strings can use significant heap; keeping them out of memory
  // during rendering leaves more room for the page bitmap buffer.
  // Older XTC files start the page table at 0x30, so they do not have the later
  // chapterOffset field even if the bytes read into that slot are non-zero.
  m_hasChapters = (m_header.hasChapters == 1 && m_header.pageTableOffset >= sizeof(XtcHeader));
  m_chaptersLoaded = false;

  if (!keepOpen) m_file.close();

  m_isOpen = true;
  LOG_DBG("XTC", "Opened file: %s (%u pages, %dx%d)", filepath, m_header.pageCount, m_defaultWidth, m_defaultHeight);
  return XtcError::OK;
}

void XtcParser::close() {
  closeFile();
  m_isOpen = false;
  m_chaptersLoaded = false;
  m_chapterOffset = 0;
  m_chapterSlots = 0;
  m_chapterCount = 0;
  m_chapterCursorSlot = 0;
  m_chapterCursorIndex = 0;
  m_title.clear();
  m_author.clear();
  m_hasChapters = false;
  memset(&m_header, 0, sizeof(m_header));
}

bool XtcParser::ensureFileOpen() {
  if (m_file.isOpen()) {
    return true;
  }
  return Storage.openFileForRead("XTC", m_filepath.c_str(), m_file);
}

void XtcParser::closeFile() {
  if (m_file.isOpen()) {
    m_file.close();
  }
}

XtcError XtcParser::readHeader() {
  // Read first 56 bytes of header
  size_t bytesRead = m_file.read(reinterpret_cast<uint8_t*>(&m_header), sizeof(XtcHeader));
  if (bytesRead != sizeof(XtcHeader)) {
    return XtcError::READ_ERROR;
  }

  // Verify magic number (accept both XTC and XTCH)
  if (m_header.magic != XTC_MAGIC && m_header.magic != XTCH_MAGIC) {
    LOG_DBG("XTC", "Invalid magic: 0x%08X (expected 0x%08X or 0x%08X)", m_header.magic, XTC_MAGIC, XTCH_MAGIC);
    return XtcError::INVALID_MAGIC;
  }

  // Determine bit depth from file magic
  m_bitDepth = (m_header.magic == XTCH_MAGIC) ? 2 : 1;

  // Check version
  // Currently, version 1.0 is the only valid version, however some generators are swapping the bytes around, so we
  // accept both 1.0 and 0.1 for compatibility
  const bool validVersion = m_header.versionMajor == 1 && m_header.versionMinor == 0 ||
                            m_header.versionMajor == 0 && m_header.versionMinor == 1;
  if (!validVersion) {
    LOG_DBG("XTC", "Unsupported version: %u.%u", m_header.versionMajor, m_header.versionMinor);
    return XtcError::INVALID_VERSION;
  }

  // Basic validation
  if (m_header.pageCount == 0) {
    return XtcError::CORRUPTED_HEADER;
  }

  LOG_DBG("XTC", "Header: magic=0x%08X (%s), ver=%u.%u, pages=%u, bitDepth=%u", m_header.magic,
          (m_header.magic == XTCH_MAGIC) ? "XTCH" : "XTC", m_header.versionMajor, m_header.versionMinor,
          m_header.pageCount, m_bitDepth);

  return XtcError::OK;
}

XtcError XtcParser::readTitle() {
  constexpr auto titleOffset = 0x38;
  if (!m_file.seek(titleOffset)) {
    return XtcError::READ_ERROR;
  }

  char titleBuf[128] = {0};
  m_file.read(titleBuf, sizeof(titleBuf) - 1);
  m_title = titleBuf;

  LOG_DBG("XTC", "Title: %s", m_title.c_str());
  return XtcError::OK;
}

XtcError XtcParser::readAuthor() {
  // Read author as null-terminated UTF-8 string with max length 64, directly following title
  constexpr auto authorOffset = 0xB8;
  if (!m_file.seek(authorOffset)) {
    return XtcError::READ_ERROR;
  }

  char authorBuf[64] = {0};
  m_file.read(authorBuf, sizeof(authorBuf) - 1);
  m_author = authorBuf;

  LOG_DBG("XTC", "Author: %s", m_author.c_str());
  return XtcError::OK;
}

XtcError XtcParser::readFirstPageInfo() {
  if (m_header.pageTableOffset == 0) {
    LOG_DBG("XTC", "Page table offset is 0, cannot read");
    return XtcError::CORRUPTED_HEADER;
  }

  // Verify the file is large enough to contain the full page table
  const uint64_t fileSize = m_file.fileSize64();
  const uint64_t pageTableSize = static_cast<uint64_t>(m_header.pageCount) * sizeof(PageTableEntry);
  if (m_header.pageTableOffset < XTC_LEGACY_HEADER_SIZE || m_header.pageTableOffset > fileSize ||
      pageTableSize > fileSize - m_header.pageTableOffset) {
    LOG_DBG("XTC",
            "Page table exceeds file bounds: file=%llu tableOffset=%llu tableSize=%llu pages=%u entrySize=%u "
            "dataOffset=%llu minTableOffset=%llu",
            static_cast<unsigned long long>(fileSize), static_cast<unsigned long long>(m_header.pageTableOffset),
            static_cast<unsigned long long>(pageTableSize), m_header.pageCount,
            static_cast<unsigned int>(sizeof(PageTableEntry)), static_cast<unsigned long long>(m_header.dataOffset),
            static_cast<unsigned long long>(XTC_LEGACY_HEADER_SIZE));
    return XtcError::CORRUPTED_HEADER;
  }

  // Read only the first entry to get default page dimensions
  // All other entries are read on-demand via readPageTableEntry()
  // This avoids allocating pageCount * 16 bytes (e.g. 65KB for 4000+ pages)
  PageTableEntry entry;
  if (!m_file.seek64(m_header.pageTableOffset)) {
    LOG_DBG("XTC", "Failed to seek to page table at %llu", m_header.pageTableOffset);
    return XtcError::READ_ERROR;
  }
  size_t bytesRead = m_file.read(reinterpret_cast<uint8_t*>(&entry), sizeof(PageTableEntry));
  if (bytesRead != sizeof(PageTableEntry)) {
    LOG_DBG("XTC", "Failed to read first page table entry");
    return XtcError::READ_ERROR;
  }

  m_defaultWidth = entry.width;
  m_defaultHeight = entry.height;

  LOG_DBG("XTC", "Page table validated: %u pages, default %dx%d", m_header.pageCount, m_defaultWidth, m_defaultHeight);
  // The pages decide the bit depth: some converters write a 1-bit container
  // header ("XTC") around 2-bit pages ("XTH"), or the other way round.
  uint32_t pageMagic = 0;
  if (entry.dataOffset <= fileSize - sizeof(pageMagic) && m_file.seek64(entry.dataOffset) &&
      m_file.read(reinterpret_cast<uint8_t*>(&pageMagic), sizeof(pageMagic)) == sizeof(pageMagic)) {
    const uint8_t pageDepth = pageMagic == XTH_MAGIC ? 2 : pageMagic == XTG_MAGIC ? 1 : 0;
    if (pageDepth != 0 && pageDepth != m_bitDepth) {
      LOG_INF("XTC", "Container says %u-bit, pages are %u-bit: following the pages", m_bitDepth, pageDepth);
      m_bitDepth = pageDepth;
    }
  }
  return XtcError::OK;
}

bool XtcParser::readPageTableEntry(uint32_t pageIndex, PageInfo& info) {
  if (pageIndex >= m_header.pageCount) {
    return false;
  }

  if (!ensureFileOpen()) {
    LOG_DBG("XTC", "Failed to reopen file for page table read");
    return false;
  }

  // Seek to the specific page table entry on the SD card
  const uint64_t entryOffset = m_header.pageTableOffset + static_cast<uint64_t>(pageIndex) * sizeof(PageTableEntry);
  if (!m_file.seek64(entryOffset)) {
    LOG_DBG("XTC", "Failed to seek to page table entry %lu at %llu", pageIndex, entryOffset);
    return false;
  }

  PageTableEntry entry;
  size_t bytesRead = m_file.read(reinterpret_cast<uint8_t*>(&entry), sizeof(PageTableEntry));
  if (bytesRead != sizeof(PageTableEntry)) {
    LOG_DBG("XTC", "Failed to read page table entry %lu", pageIndex);
    return false;
  }

  info.offset = entry.dataOffset;
  info.size = entry.dataSize;
  info.width = entry.width;
  info.height = entry.height;
  info.bitDepth = m_bitDepth;
  return true;
}

namespace {
constexpr size_t chapterRecordSize = 96;
// List selection and action values use signed 16-bit indexes.
constexpr uint16_t maxChapterRows = 32767;
}

void XtcParser::loadChapterIndex() {
  if (m_chaptersLoaded || !m_hasChapters) return;
  m_chaptersLoaded = true;
  if (!ensureFileOpen()) return;

  uint64_t offset = 0;
  if (!m_file.seek64(0x30) || m_file.read(&offset, sizeof(offset)) != sizeof(offset)) return;
  const uint64_t fileSize = m_file.fileSize64();
  if (offset < sizeof(XtcHeader) || offset >= fileSize) return;

  uint64_t end = fileSize;
  for (uint64_t boundary : {m_header.pageTableOffset, m_header.dataOffset, m_header.thumbOffset,
                            m_header.metadataOffset}) {
    if (boundary > offset && boundary < end) end = boundary;
  }
  const auto slots = static_cast<uint16_t>(
      std::min<uint64_t>((end - offset) / chapterRecordSize, maxChapterRows));
  m_chapterOffset = offset;
  for (uint16_t slot = 0; slot < slots; ++slot) {
    const auto record = readChapterRecord(slot, nullptr);
    if (record == ChapterRecord::End) break;
    ++m_chapterSlots;
    if (record == ChapterRecord::Valid) ++m_chapterCount;
  }
  LOG_DBG("XTC", "Chapters: %u", static_cast<unsigned>(m_chapterCount));
}

XtcParser::ChapterRecord XtcParser::readChapterRecord(uint16_t slot, ChapterInfo* chapter, bool includeName) {
  uint8_t record[chapterRecordSize];
  if (!m_file.seek64(m_chapterOffset + static_cast<uint64_t>(slot) * sizeof(record)) ||
      m_file.read(record, sizeof(record)) != sizeof(record)) {
    return ChapterRecord::End;
  }
  uint16_t start, end;
  memcpy(&start, record + 80, sizeof(start));
  memcpy(&end, record + 82, sizeof(end));
  if (record[0] == 0 && start == 0 && end == 0) return ChapterRecord::End;
  if (start > 0) --start;
  if (end > 0) --end;
  if (start >= m_header.pageCount) return ChapterRecord::Skip;
  end = std::min<uint16_t>(end, m_header.pageCount - 1);
  if (start > end) return ChapterRecord::Skip;
  if (chapter) {
    if (includeName) {
      const auto* name = reinterpret_cast<const char*>(record);
      chapter->name.assign(name, strnlen(name, 80));
    }
    chapter->startPage = start;
    chapter->endPage = end;
  }
  return ChapterRecord::Valid;
}

uint16_t XtcParser::getChapterCount() {
  loadChapterIndex();
  return m_chapterCount;
}

bool XtcParser::getChapter(uint16_t index, ChapterInfo& chapter) {
  if (index >= getChapterCount() || !ensureFileOpen()) return false;
  // In the common case all slots are valid, so seeking is direct.
  if (m_chapterCount == m_chapterSlots) return readChapterRecord(index, &chapter) == ChapterRecord::Valid;
  uint16_t slot = index >= m_chapterCursorIndex ? m_chapterCursorSlot : 0;
  uint16_t logical = index >= m_chapterCursorIndex ? m_chapterCursorIndex : 0;
  for (; slot < m_chapterSlots; ++slot) {
    const auto result = readChapterRecord(slot, &chapter);
    if (result == ChapterRecord::End) break;
    if (result == ChapterRecord::Skip) continue;
    if (logical++ == index) {
      m_chapterCursorSlot = slot;
      m_chapterCursorIndex = index;
      return true;
    }
  }
  return false;
}

int XtcParser::findChapterForPage(uint32_t page, ChapterInfo& chapter) {
  if (getChapterCount() == 0 || !ensureFileOpen()) return -1;
  int index = 0;
  for (uint16_t slot = 0; slot < m_chapterSlots; ++slot) {
    const auto result = readChapterRecord(slot, &chapter, false);
    if (result == ChapterRecord::End) break;
    if (result == ChapterRecord::Skip) continue;
    if (page >= chapter.startPage && page <= chapter.endPage) {
      return readChapterRecord(slot, &chapter) == ChapterRecord::Valid ? index : -1;
    }
    ++index;
  }
  return -1;
}

bool XtcParser::getPageInfo(uint32_t pageIndex, PageInfo& info) { return readPageTableEntry(pageIndex, info); }

size_t XtcParser::loadPage(uint32_t pageIndex, uint8_t* buffer, size_t bufferSize, PageLoadTiming* timing,
                           const std::atomic<bool>* cancelPrefetch) {
  if (cancelPrefetch && cancelPrefetch->load()) return 0;
  if (timing) *timing = {};
  if (!m_isOpen) {
    m_lastError = XtcError::FILE_NOT_FOUND;
    return 0;
  }

  if (pageIndex >= m_header.pageCount) {
    m_lastError = XtcError::PAGE_OUT_OF_RANGE;
    return 0;
  }

  PageInfo page;
  if (!readPageTableEntry(pageIndex, page)) {
    m_lastError = XtcError::READ_ERROR;
    return 0;
  }

  if (!ensureFileOpen()) {
    m_lastError = XtcError::FILE_NOT_FOUND;
    return 0;
  }

  // Seek to page data
  if (!m_file.seek64(page.offset)) {
    LOG_DBG("XTC", "Failed to seek to page %u at offset %llu", pageIndex, static_cast<unsigned long long>(page.offset));
    m_lastError = XtcError::READ_ERROR;
    return 0;
  }

  // Read page header (XTG for 1-bit, XTH for 2-bit - same structure)
  XtgPageHeader pageHeader;
  size_t headerRead = m_file.read(reinterpret_cast<uint8_t*>(&pageHeader), sizeof(XtgPageHeader));
  if (headerRead != sizeof(XtgPageHeader)) {
    LOG_DBG("XTC", "Failed to read page header for page %u", pageIndex);
    m_lastError = XtcError::READ_ERROR;
    return 0;
  }

  // Verify page magic (XTG for 1-bit, XTH for 2-bit)
  const uint32_t expectedMagic = (m_bitDepth == 2) ? XTH_MAGIC : XTG_MAGIC;
  if (pageHeader.magic != expectedMagic) {
    LOG_DBG("XTC", "Invalid page magic for page %u: 0x%08X (expected 0x%08X)", pageIndex, pageHeader.magic,
            expectedMagic);
    m_lastError = XtcError::INVALID_MAGIC;
    return 0;
  }

  // Calculate bitmap size based on bit depth
  // XTG (1-bit): Row-major, ((width+7)/8) * height bytes
  // XTH (2-bit): Two column-major bit planes; each column occupies ceil(height/8) bytes
  size_t bitmapSize;
  if (m_bitDepth == 2) {
    bitmapSize = static_cast<size_t>(pageHeader.width) * ((static_cast<size_t>(pageHeader.height) + 7) / 8) * 2;
  } else {
    bitmapSize = ((pageHeader.width + 7) / 8) * pageHeader.height;
  }

  const bool compressed = pageHeader.compression == PageCompression::Lz4;
  if (cancelPrefetch && (!compressed || cancelPrefetch->load())) return 0;
  if (pageHeader.compression != PageCompression::None && !compressed) {
    m_lastError = XtcError::DECOMPRESSION_ERROR;
    return 0;
  }

  if (!compressed && pageHeader.dataSize != bitmapSize) {
    LOG_DBG("XTC", "Page %u payload size mismatch: declared %lu, expected %lu", pageIndex,
            static_cast<unsigned long>(pageHeader.dataSize), static_cast<unsigned long>(bitmapSize));
    m_lastError = XtcError::CORRUPTED_HEADER;
    return 0;
  }

  // Check buffer size
  if (bufferSize < bitmapSize) {
    LOG_DBG("XTC", "Buffer too small: need %u, have %u", bitmapSize, bufferSize);
    m_lastError = XtcError::MEMORY_ERROR;
    return 0;
  }

  if (compressed) {
    const uint64_t fileSize = m_file.fileSize64();
    // The reader draws every page using the first page's dimensions.
    if (pageHeader.width != page.width || pageHeader.height != page.height || page.width != m_defaultWidth ||
        page.height != m_defaultHeight || bitmapSize == 0 || pageHeader.dataSize == 0 ||
        page.size < sizeof(XtgPageHeader) ||
        pageHeader.dataSize != page.size - sizeof(XtgPageHeader) || page.offset > fileSize ||
        page.size > fileSize - page.offset) {
      m_lastError = XtcError::CORRUPTED_HEADER;
      return 0;
    }
    const int64_t decodeStarted = timing ? esp_timer_get_time() : 0;
    const bool decoded = decodeLz4Page(m_file, pageHeader.dataSize, buffer, bitmapSize,
                                       timing ? &timing->lz4ReadUs : nullptr, cancelPrefetch);
    if (timing) {
      timing->lz4 = true;
      timing->lz4Us = esp_timer_get_time() - decodeStarted;
    }
    if (!decoded) {
      m_lastError = XtcError::DECOMPRESSION_ERROR;
      return 0;
    }
    m_lastError = XtcError::OK;
    return bitmapSize;
  }

  // Read bitmap data
  size_t bytesRead = m_file.read(buffer, bitmapSize);
  if (bytesRead != bitmapSize) {
    LOG_DBG("XTC", "Page read error: expected %u, got %u", bitmapSize, bytesRead);
    m_lastError = XtcError::READ_ERROR;
    return 0;
  }

  m_lastError = XtcError::OK;
  return bytesRead;
}

XtcError XtcParser::loadPageStreaming(uint32_t pageIndex,
                                      std::function<void(const uint8_t* data, size_t size, size_t offset)> callback,
                                      size_t chunkSize) {
  if (!m_isOpen) {
    return XtcError::FILE_NOT_FOUND;
  }

  if (pageIndex >= m_header.pageCount) {
    return XtcError::PAGE_OUT_OF_RANGE;
  }

  PageInfo page;
  if (!readPageTableEntry(pageIndex, page)) {
    return XtcError::READ_ERROR;
  }

  if (!ensureFileOpen()) {
    return XtcError::FILE_NOT_FOUND;
  }

  // Seek to page data
  if (!m_file.seek64(page.offset)) {
    return XtcError::READ_ERROR;
  }

  // Read and skip page header (XTG for 1-bit, XTH for 2-bit)
  XtgPageHeader pageHeader;
  size_t headerRead = m_file.read(reinterpret_cast<uint8_t*>(&pageHeader), sizeof(XtgPageHeader));
  const uint32_t expectedMagic = (m_bitDepth == 2) ? XTH_MAGIC : XTG_MAGIC;
  if (headerRead != sizeof(XtgPageHeader) || pageHeader.magic != expectedMagic) {
    return XtcError::READ_ERROR;
  }
  if (pageHeader.compression != PageCompression::None) {
    return XtcError::DECOMPRESSION_ERROR;
  }

  // Calculate bitmap size based on bit depth
  // XTG (1-bit): Row-major, ((width+7)/8) * height bytes
  // XTH (2-bit): Two column-major bit planes; each column occupies ceil(height/8) bytes
  size_t bitmapSize;
  if (m_bitDepth == 2) {
    bitmapSize = static_cast<size_t>(pageHeader.width) * ((static_cast<size_t>(pageHeader.height) + 7) / 8) * 2;
  } else {
    bitmapSize = ((pageHeader.width + 7) / 8) * pageHeader.height;
  }

  if (pageHeader.dataSize != bitmapSize) {
    LOG_DBG("XTC", "Page %u payload size mismatch: declared %lu, expected %lu", pageIndex,
            static_cast<unsigned long>(pageHeader.dataSize), static_cast<unsigned long>(bitmapSize));
    return XtcError::CORRUPTED_HEADER;
  }

  // Read in chunks
  std::vector<uint8_t> chunk(chunkSize);
  size_t totalRead = 0;

  while (totalRead < bitmapSize) {
    size_t toRead = std::min(chunkSize, bitmapSize - totalRead);
    size_t bytesRead = m_file.read(chunk.data(), toRead);

    if (bytesRead == 0) {
      return XtcError::READ_ERROR;
    }

    callback(chunk.data(), bytesRead, totalRead);
    totalRead += bytesRead;
  }

  return XtcError::OK;
}

}  // namespace xtc
