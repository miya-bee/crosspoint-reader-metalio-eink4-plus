#include <HalStorage.h>
#include <XtcParser.h>
#include <gtest/gtest.h>

#include <cstring>
#include <limits>
#include <vector>

using namespace xtc;

namespace {

constexpr const char* kPath = "/book.xtc";
constexpr uint16_t kSide = 8;
constexpr uint8_t kFill = 0x55;

// 1-bit pages are row-major ((w+7)/8 * h); 2-bit pages are two column-major planes (w * ceil(h/8) * 2).
uint32_t payloadSize(uint32_t pageMagic) { return pageMagic == XTH_MAGIC ? kSide * ((kSide + 7) / 8) * 2 : 8; }

// One-page book: header, one page table entry, one page.
std::vector<uint8_t> buildBook(uint32_t containerMagic, uint32_t pageMagic) {
  XtcHeader header{};
  header.magic = containerMagic;
  header.versionMajor = 1;
  header.pageCount = 1;
  header.pageTableOffset = sizeof(XtcHeader);
  header.dataOffset = sizeof(XtcHeader) + sizeof(PageTableEntry);

  XtgPageHeader page{};
  page.magic = pageMagic;
  page.width = kSide;
  page.height = kSide;
  page.dataSize = payloadSize(pageMagic);

  PageTableEntry entry{header.dataOffset, static_cast<uint32_t>(sizeof(XtgPageHeader) + page.dataSize), kSide, kSide};

  std::vector<uint8_t> bytes(header.dataOffset + sizeof(XtgPageHeader) + page.dataSize, kFill);
  std::memcpy(bytes.data(), &header, sizeof(header));
  std::memcpy(bytes.data() + header.pageTableOffset, &entry, sizeof(entry));
  std::memcpy(bytes.data() + header.dataOffset, &page, sizeof(page));
  return bytes;
}

PageTableEntry* firstEntry(std::vector<uint8_t>& bytes) {
  return reinterpret_cast<PageTableEntry*>(bytes.data() + sizeof(XtcHeader));
}

std::vector<uint8_t> buildCompressedBook(uint32_t containerMagic, uint32_t pageMagic,
                                         const std::vector<uint8_t>& block) {
  auto bytes = buildBook(containerMagic, pageMagic);
  auto& entry = *firstEntry(bytes);
  const size_t pageOffset = entry.dataOffset;
  XtgPageHeader page;
  std::memcpy(&page, bytes.data() + pageOffset, sizeof(page));
  page.compression = PageCompression::Lz4;
  page.dataSize = static_cast<uint32_t>(block.size());
  entry.dataSize = sizeof(page) + page.dataSize;
  std::memcpy(bytes.data() + pageOffset, &page, sizeof(page));
  bytes.resize(pageOffset + sizeof(page));
  bytes.insert(bytes.end(), block.begin(), block.end());
  return bytes;
}

TEST(XtcParser, LoadsLz4MonoAndGrayscalePages) {
  const std::vector<uint8_t> mono{0x80, 1, 2, 3, 4, 5, 6, 7, 8};
  const std::vector<uint8_t> gray{0x16, 0x55, 1, 0, 0x50, 1, 2, 3, 4, 5};
  for (const bool grayscale : {false, true}) {
    Storage.setFile(kPath, grayscale ? buildCompressedBook(XTCH_MAGIC, XTH_MAGIC, gray)
                                     : buildCompressedBook(XTC_MAGIC, XTG_MAGIC, mono));
    XtcParser parser;
    ASSERT_EQ(parser.open(kPath), XtcError::OK);
    uint8_t output[16]{};
    const size_t expected = grayscale ? 16 : 8;
    ASSERT_EQ(parser.loadPage(0, output, expected - 1), 0u);
    EXPECT_EQ(parser.getLastError(), XtcError::MEMORY_ERROR);
    ASSERT_EQ(parser.loadPage(0, output, expected), expected);
    if (grayscale) {
      for (size_t i = 0; i < 11; ++i) EXPECT_EQ(output[i], 0x55);
      EXPECT_EQ(std::memcmp(output + 11, gray.data() + 5, 5), 0);
    } else {
      EXPECT_EQ(std::memcmp(output, mono.data() + 1, expected), 0);
    }
  }
}

TEST(XtcParser, RejectsMalformedLz4Pages) {
  const std::vector<std::vector<uint8_t>> malformed{
      {0xF0},                      // Missing extended literal length.
      {0x10, 0x55, 0, 0},         // Zero match offset.
      {0x10, 0x55, 2, 0},         // Match offset exceeds decoded prefix.
      {0x14, 0x55, 1, 0, 0x00},   // Match exceeds the bitmap buffer.
      {0x20, 0x55, 0x55},         // Output is too short.
  };
  for (const auto& block : malformed) {
    Storage.setFile(kPath, buildCompressedBook(XTC_MAGIC, XTG_MAGIC, block));
    XtcParser parser;
    ASSERT_EQ(parser.open(kPath), XtcError::OK);
    uint8_t output[8]{};
    EXPECT_EQ(parser.loadPage(0, output, sizeof(output)), 0u);
    EXPECT_EQ(parser.getLastError(), XtcError::DECOMPRESSION_ERROR);
  }
}

TEST(XtcParser, RejectsLz4PayloadBeyondPageTableEntry) {
  auto bytes = buildCompressedBook(XTC_MAGIC, XTG_MAGIC, {0x80, 1, 2, 3, 4, 5, 6, 7, 8});
  --firstEntry(bytes)->dataSize;
  Storage.setFile(kPath, std::move(bytes));

  XtcParser parser;
  ASSERT_EQ(parser.open(kPath), XtcError::OK);
  uint8_t output[8]{};
  EXPECT_EQ(parser.loadPage(0, output, sizeof(output)), 0u);
  EXPECT_EQ(parser.getLastError(), XtcError::CORRUPTED_HEADER);
}

TEST(XtcParser, RejectsLz4PageWithDifferentWidthThanFirstPage) {
  auto bytes = buildCompressedBook(XTC_MAGIC, XTG_MAGIC, {0x80, 1, 2, 3, 4, 5, 6, 7, 8});
  auto entry = *firstEntry(bytes);
  bytes.insert(bytes.begin() + entry.dataOffset, sizeof(PageTableEntry), 0);
  entry.dataOffset += sizeof(PageTableEntry);
  XtcHeader header;
  std::memcpy(&header, bytes.data(), sizeof(header));
  header.pageCount = 2;
  header.dataOffset = entry.dataOffset;
  std::memcpy(bytes.data(), &header, sizeof(header));
  std::memcpy(bytes.data() + header.pageTableOffset + sizeof(PageTableEntry), &entry, sizeof(entry));
  // Different widths produce the same decoded size with byte padding.
  entry.width = kSide - 1;
  std::memcpy(bytes.data() + header.pageTableOffset, &entry, sizeof(entry));
  Storage.setFile(kPath, std::move(bytes));

  XtcParser parser;
  ASSERT_EQ(parser.open(kPath), XtcError::OK);
  uint8_t output[8]{};
  EXPECT_EQ(parser.loadPage(1, output, sizeof(output)), 0u);
  EXPECT_EQ(parser.getLastError(), XtcError::CORRUPTED_HEADER);
}

TEST(XtcParser, SpeculativeLoadSkipsUncompressedPagesAndHonorsCancellation) {
  uint8_t output[8]{};
  std::atomic<bool> cancelled{false};
  Storage.setFile(kPath, buildBook(XTC_MAGIC, XTG_MAGIC));

  XtcParser parser;
  ASSERT_EQ(parser.open(kPath), XtcError::OK);
  EXPECT_EQ(parser.loadPage(0, output, sizeof(output), nullptr, &cancelled), 0u);
  ASSERT_EQ(parser.loadPage(0, output, sizeof(output)), sizeof(output));
  EXPECT_EQ(output[0], kFill);
  parser.close();

  Storage.setFile(kPath, buildCompressedBook(XTC_MAGIC, XTG_MAGIC, {0x80, 1, 2, 3, 4, 5, 6, 7, 8}));
  ASSERT_EQ(parser.open(kPath), XtcError::OK);
  cancelled.store(true);
  EXPECT_EQ(parser.loadPage(0, output, sizeof(output), nullptr, &cancelled), 0u);
  EXPECT_EQ(output[0], kFill);
  cancelled.store(false);
  ASSERT_EQ(parser.loadPage(0, output, sizeof(output), nullptr, &cancelled), sizeof(output));
  EXPECT_EQ(output[0], 1);
  EXPECT_EQ(output[7], 8);
}

struct DepthCase {
  const char* name;
  uint32_t containerMagic;
  uint32_t pageMagic;
  uint8_t expectedDepth;
};

class XtcParserDepth : public ::testing::TestWithParam<DepthCase> {};

// Matching files keep working, and mismatched ones (xtctool writes "XTC\0" around
// "XTH\0" pages) follow the bit depth of their pages.
TEST_P(XtcParserDepth, BitDepthFollowsPagesAndPageLoads) {
  const DepthCase& c = GetParam();
  Storage.setFile(kPath, buildBook(c.containerMagic, c.pageMagic));

  XtcParser parser;
  ASSERT_EQ(parser.open(kPath), XtcError::OK);
  EXPECT_EQ(parser.getBitDepth(), c.expectedDepth);

  PageInfo info{};
  ASSERT_TRUE(parser.getPageInfo(0, info));
  EXPECT_EQ(info.bitDepth, c.expectedDepth);

  const size_t expected = payloadSize(c.pageMagic);
  uint8_t buffer[64]{};
  ASSERT_EQ(parser.loadPage(0, buffer, sizeof(buffer)), expected);
  for (size_t i = 0; i < expected; i++) EXPECT_EQ(buffer[i], kFill) << "byte " << i;

  EXPECT_EQ(parser.loadPage(0, buffer, expected - 1), 0u);
  EXPECT_EQ(parser.getLastError(), XtcError::MEMORY_ERROR);

  size_t streamed = 0;
  const XtcError status = parser.loadPageStreaming(
      0,
      [&](const uint8_t* data, size_t size, size_t offset) {
        EXPECT_EQ(offset, streamed);
        for (size_t i = 0; i < size; i++) EXPECT_EQ(data[i], kFill);
        streamed += size;
      },
      3);
  EXPECT_EQ(status, XtcError::OK);
  EXPECT_EQ(streamed, expected);
}

INSTANTIATE_TEST_SUITE_P(Containers, XtcParserDepth,
                         ::testing::Values(DepthCase{"XtcWithXtgPages", XTC_MAGIC, XTG_MAGIC, 1},
                                           DepthCase{"XtchWithXthPages", XTCH_MAGIC, XTH_MAGIC, 2},
                                           DepthCase{"XtcWithXthPages", XTC_MAGIC, XTH_MAGIC, 2},
                                           DepthCase{"XtchWithXtgPages", XTCH_MAGIC, XTG_MAGIC, 1}),
                         [](const ::testing::TestParamInfo<DepthCase>& info) { return info.param.name; });

// An unknown first-page magic does not override the container; the page is still rejected.
TEST(XtcParser, UnknownPageMagicKeepsContainerDepth) {
  for (const uint32_t container : {XTC_MAGIC, XTCH_MAGIC}) {
    Storage.setFile(kPath, buildBook(container, 0x12345678));
    XtcParser parser;
    ASSERT_EQ(parser.open(kPath), XtcError::OK);
    EXPECT_EQ(parser.getBitDepth(), container == XTCH_MAGIC ? 2 : 1);
    uint8_t buffer[64]{};
    EXPECT_EQ(parser.loadPage(0, buffer, sizeof(buffer)), 0u);
    EXPECT_EQ(parser.getLastError(), XtcError::INVALID_MAGIC);
  }
}

// A first-page offset beyond the file (including one that would overflow offset + 4)
// is ignored by the probe: open still succeeds with the container depth, the page fails.
TEST(XtcParser, OutOfRangeFirstPageOffsetKeepsContainerDepth) {
  for (const uint64_t offset : {uint64_t{1} << 40, std::numeric_limits<uint64_t>::max() - 1}) {
    auto bytes = buildBook(XTC_MAGIC, XTH_MAGIC);
    firstEntry(bytes)->dataOffset = offset;
    Storage.setFile(kPath, std::move(bytes));
    XtcParser parser;
    ASSERT_EQ(parser.open(kPath), XtcError::OK);
    EXPECT_EQ(parser.getBitDepth(), 1);
    uint8_t buffer[64]{};
    EXPECT_EQ(parser.loadPage(0, buffer, sizeof(buffer)), 0u);
  }
}

// A first page cut off inside its magic is ignored the same way.
TEST(XtcParser, TruncatedFirstPageKeepsContainerDepth) {
  auto bytes = buildBook(XTC_MAGIC, XTH_MAGIC);
  bytes.resize(sizeof(XtcHeader) + sizeof(PageTableEntry) + 2);
  Storage.setFile(kPath, std::move(bytes));
  XtcParser parser;
  ASSERT_EQ(parser.open(kPath), XtcError::OK);
  EXPECT_EQ(parser.getBitDepth(), 1);
  uint8_t buffer[64]{};
  EXPECT_EQ(parser.loadPage(0, buffer, sizeof(buffer)), 0u);
}

}  // namespace
