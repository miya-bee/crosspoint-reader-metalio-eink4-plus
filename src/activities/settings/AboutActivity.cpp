#include "AboutActivity.h"

#include <BoardConfig.h>
#include <GfxRenderer.h>
#include <HalClock.h>
#include <HalFrontlight.h>
#include <HalStorage.h>
#include <HalSystem.h>
#include <HalTiltSensor.h>
#include <I18n.h>
#include <esp_mac.h>

#include <cstdio>

#include "MappedInputManager.h"
#include "activities/RenderLock.h"
#include "components/UITheme.h"
#if FREEINK_DEVICE_METALIO_EINK4_PLUS
#include "network/FirmwareFlasher.h"
#endif

namespace fui = freeink::ui;

namespace {
enum MenuItem {
  ITEM_DEVICE = 0,
  ITEM_FIRMWARE,
#if FREEINK_DEVICE_METALIO_EINK4_PLUS
  ITEM_FIRMWARE_FILENAME,
#endif
  ITEM_CHIP,
  ITEM_FLASH,
  ITEM_SD_SIZE,
  ITEM_SD_USED,
  ITEM_SD_FREE,
  ITEM_DISPLAY,
#if FREEINK_DEVICE_PICCO
  ITEM_PANEL,
#endif
  ITEM_RESOLUTION,
  ITEM_TOUCH,
  ITEM_FRONTLIGHT,
  ITEM_RTC,
  ITEM_IMU,
  ITEM_MAC,
#if FREEINK_DEVICE_EEGO_A4
  ITEM_UID,
#endif
  ITEM_ENUM_COUNT,
};
static_assert(ITEM_ENUM_COUNT == AboutActivity::ITEM_COUNT, "About rows and ITEM_COUNT differ");

constexpr StrId menuNames[AboutActivity::ITEM_COUNT] = {
    StrId::STR_ABOUT_DEVICE,
    StrId::STR_ABOUT_FIRMWARE,
#if FREEINK_DEVICE_METALIO_EINK4_PLUS
    StrId::STR_RUNNING_FIRMWARE,
#endif
    StrId::STR_ABOUT_CHIP,
    StrId::STR_ABOUT_FLASH,
    StrId::STR_ABOUT_SD_SIZE,
    StrId::STR_ABOUT_SD_USED,
    StrId::STR_ABOUT_SD_FREE,
    StrId::STR_ABOUT_DISPLAY,
#if FREEINK_DEVICE_PICCO
    StrId::STR_ABOUT_PANEL,
#endif
    StrId::STR_ABOUT_RESOLUTION,
    StrId::STR_ABOUT_TOUCH,
    StrId::STR_ABOUT_FRONTLIGHT,
    StrId::STR_ABOUT_RTC,
    StrId::STR_ABOUT_IMU,
    StrId::STR_ABOUT_MAC,
#if FREEINK_DEVICE_EEGO_A4
    StrId::STR_ABOUT_UID,
#endif
};

// "14.5 GB" / "35 MB": GiB with one decimal, MiB below 1 GiB.
std::string formatBytes(const uint64_t bytes) {
  char buf[24];
  constexpr uint64_t MIB = 1024ull * 1024ull;
  constexpr uint64_t GIB = 1024ull * MIB;
  if (bytes >= GIB) {
    const uint64_t tenths = (bytes * 10 + GIB / 2) / GIB;
    snprintf(buf, sizeof(buf), "%u.%u GB", static_cast<unsigned>(tenths / 10), static_cast<unsigned>(tenths % 10));
  } else {
    snprintf(buf, sizeof(buf), "%u MB", static_cast<unsigned>((bytes + MIB / 2) / MIB));
  }
  return buf;
}

// Chip part numbers, not user prose — deliberately untranslated.
const char* displayControllerName(const BoardConfig::DisplayController c) {
  switch (c) {
    case BoardConfig::DisplayController::SSD1677:
      return "SSD1677";
    case BoardConfig::DisplayController::UC8253:
      return "UC8253";
    case BoardConfig::DisplayController::ED2208:
      return "ED2208";
    case BoardConfig::DisplayController::LgfxEpd:
      return "LovyanGFX EPD";
    case BoardConfig::DisplayController::IT8951:
      return "IT8951";
    case BoardConfig::DisplayController::UC8279:
      return "UC8279";
    case BoardConfig::DisplayController::UC8179:
      return "UC8179";
    case BoardConfig::DisplayController::UC8279C:
      return "UC8279C";
    case BoardConfig::DisplayController::Epdiy:
      return "EPDiy";
  }
  return "?";
}

const char* touchControllerName(const BoardConfig::TouchController c) {
  switch (c) {
    case BoardConfig::TouchController::None:
      return nullptr;
    case BoardConfig::TouchController::Chsc6x:
      return "CHSC6X";
    case BoardConfig::TouchController::Gt911:
      return "GT911";
    case BoardConfig::TouchController::Ft5x06:
      return "FT5x06";
    case BoardConfig::TouchController::Ft6336u:
      return "FT6336U";
    case BoardConfig::TouchController::Gslx680:
      return "GSLX680";
    case BoardConfig::TouchController::Cst816s:
      return "CST816S";
    case BoardConfig::TouchController::Tma525c:
      return "TMA525C";
  }
  return "?";
}
}  // namespace

AboutActivity::AboutActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
    : UiListActivity("About", renderer, mappedInput) {}

const char* AboutActivity::headerTitle() const { return tr(STR_ABOUT); }

void AboutActivity::onEnter() {
  UiListActivity::onEnter();
  for (int i = 0; i < ITEM_COUNT; i++) {
    rowItems_[i].label = I18N.get(menuNames[i]);
    rowItems_[i].actionValue = static_cast<int16_t>(i);
  }

  char buf[32];
  // Hardware and firmware information is fixed after boot; fill it once here.
  // BoardConfig::ACTIVE reflects RUNTIME detection: selectDevice() picked the
  // profile and applyXteinkDisplayController() may have promoted the display
  // controller to the panel actually found on the bus.
  rowValues_[ITEM_DEVICE] = BoardConfig::ACTIVE.name;
#if FREEINK_DEVICE_EEGO_A4
  uint32_t uid = 0;
  if (HalSystem::getEegoUid(uid)) {
    snprintf(buf, sizeof(buf), "%lu", static_cast<unsigned long>(uid));
    rowValues_[ITEM_UID] = buf;
  } else {
    rowValues_[ITEM_UID] = tr(STR_ABOUT_ERROR);
  }
#endif
  rowValues_[ITEM_FIRMWARE] = CROSSPOINT_VERSION;
#if FREEINK_DEVICE_METALIO_EINK4_PLUS
  rowValues_[ITEM_FIRMWARE_FILENAME] = firmware_flash::runningFirmwareFilename();
  if (rowValues_[ITEM_FIRMWARE_FILENAME].empty()) {
    rowValues_[ITEM_FIRMWARE_FILENAME] = tr(STR_FIRMWARE_NAME_UNKNOWN);
  }
#endif
  snprintf(buf, sizeof(buf), "%s rev %u", ESP.getChipModel(), static_cast<unsigned>(ESP.getChipRevision()));
  rowValues_[ITEM_CHIP] = buf;
  snprintf(buf, sizeof(buf), "%u MB", static_cast<unsigned>(ESP.getFlashChipSize() / (1024u * 1024u)));
  rowValues_[ITEM_FLASH] = buf;
  // The profile names a boot default; boards that probe their panel (Picco,
  // Sticky) can run another driver, and the driver knows which.
  const char* liveController = display.controllerName();
  rowValues_[ITEM_DISPLAY] =
      liveController ? liveController : displayControllerName(BoardConfig::ACTIVE.displayController);
#if FREEINK_DEVICE_PICCO
  const char* panel = display.panelName();
  rowValues_[ITEM_PANEL] = panel ? panel : tr(STR_ABOUT_UNKNOWN);
#endif
  snprintf(buf, sizeof(buf), "%ux%u", static_cast<unsigned>(BoardConfig::ACTIVE.displayWidth),
           static_cast<unsigned>(BoardConfig::ACTIVE.displayHeight));
  rowValues_[ITEM_RESOLUTION] = buf;
  const char* touch = touchControllerName(BoardConfig::ACTIVE.touch.controller);
  rowValues_[ITEM_TOUCH] = touch ? touch : tr(STR_NO);
  rowValues_[ITEM_FRONTLIGHT] = Frontlight.present() ? tr(STR_YES) : tr(STR_NO);
  rowValues_[ITEM_RTC] = halClock.isAvailable() ? tr(STR_YES) : tr(STR_NO);
  rowValues_[ITEM_IMU] = halTiltSensor.isAvailable() ? tr(STR_YES) : tr(STR_NO);
  uint8_t mac[6] = {0};
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  rowValues_[ITEM_MAC] = buf;

  // The used-space scan walks the whole FAT (seconds on a large card): answer the press with "Loading" first.
  // onEnter runs without the render lock; take it for the popup.
  {
    RenderLock lock;
    GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  }
  // The firmware does not boot without a card, so About always has one.
  const uint64_t sdTotal = Storage.sdTotalBytes();
  rowValues_[ITEM_SD_SIZE] = formatBytes(sdTotal);
  uint64_t sdUsed = 0;
  if (Storage.sdUsedBytes(sdUsed)) {
    rowValues_[ITEM_SD_USED] = formatBytes(sdUsed);
    rowValues_[ITEM_SD_FREE] = formatBytes(sdUsed <= sdTotal ? sdTotal - sdUsed : 0);
  } else {
    rowValues_[ITEM_SD_USED] = rowValues_[ITEM_SD_FREE] = tr(STR_ABOUT_ERROR);
  }
}

void AboutActivity::buildScreen(UiScreen& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  screen.setContentMarginFromScreen(fui::Insets{static_cast<int16_t>(metrics.topPadding + metrics.headerHeight), 0,
                                                static_cast<int16_t>(metrics.buttonHintsHeight), 0});
  screen.spacer(static_cast<int16_t>(metrics.verticalSpacing));

  for (int i = 0; i < ITEM_COUNT; i++) {
    rowItems_[i].value = rowValues_[i].c_str();
  }
#if FREEINK_DEVICE_METALIO_EINK4_PLUS
  // Use the whole row width for the two firmware strings instead of the value column.
  for (const auto item : {ITEM_FIRMWARE, ITEM_FIRMWARE_FILENAME}) {
    rowItems_[item].value = nullptr;
    rowItems_[item].subtitle = rowValues_[item].c_str();
  }
#endif

  fui::ListProps props;
  props.items = rowItems_;
  props.count = ITEM_COUNT;
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch;  // physical buttons stay in loop()
  props.valueInset = 8;
  props.labelText = screen.theme().smallText;
  props.labelText.maxLines = 1;
#if FREEINK_DEVICE_METALIO_EINK4_PLUS
  props.subtitleText = screen.theme().smallText;
  props.subtitleText.maxLines = 16;
#endif
  syncListViewport(screen, props);
  screen.list(props);
}
