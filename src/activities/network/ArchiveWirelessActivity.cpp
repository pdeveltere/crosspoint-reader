#include "ArchiveWirelessActivity.h"

#include <ESPmDNS.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalGPIO.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <WiFi.h>

#include "MappedInputManager.h"
#include "SilentRestart.h"
#include "WifiSelectionActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/TaskWatchdog.h"

namespace {
constexpr char HOSTNAME[] = "crosspoint";
// Each repaint drives the panel, so progress is shown only this often.
constexpr unsigned long REPAINT_MS = 5000;
constexpr int STATUS_LINES = 3;
}  // namespace

void ArchiveWirelessActivity::onEnter() {
  Activity::onEnter();
  requestUpdate();

  if (WiFi.status() == WL_CONNECTED) {
    connectedIP = WiFi.localIP().toString().c_str();
    connectedSSID = WiFi.SSID().c_str();
    startWebServer();
    return;
  }
  auto wifiSelection = makeUniqueNoThrow<WifiSelectionActivity>(renderer, mappedInput);
  if (!wifiSelection) {
    LOG_ERR("ARCH", "OOM: Wi-Fi selection");
    state = State::ERROR;
    return;
  }
  startActivityForResult(std::move(wifiSelection), [this](const ActivityResult& result) {
    if (result.isCancelled) {
      finish();
      return;
    }
    const auto& wifi = std::get<WifiResult>(result.data);
    connectedIP = wifi.ip;
    connectedSSID = wifi.ssid;
    startWebServer();
  });
}

void ArchiveWirelessActivity::onExit() {
  Activity::onExit();
  webServer.reset();
  MDNS.end();
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(false);
    delay(30);
    silentRestart();
  }
}

void ArchiveWirelessActivity::startWebServer() {
  state = State::SERVER_STARTING;
  requestUpdate();

  // The app finds the reader by broadcast; the name is for browsers.
  MDNS.end();
  if (!MDNS.begin(HOSTNAME)) LOG_DBG("ARCH", "mDNS failed");

  webServer = makeUniqueNoThrow<CrossPointWebServer>();
  if (webServer) {
    webServer->setUploadCancelCheck([this] { return onUploadChunk(); });
    webServer->begin(renderer);
  }
  state = serving() ? State::SERVER_RUNNING : State::ERROR;
  requestUpdate();
}

bool ArchiveWirelessActivity::onUploadChunk() {
  mappedInput.update(true);
  if (gpio.rawInputActive()) {
    delay(6);  // a second sample, past the button debounce
    mappedInput.update(true);
  }
  leaveRequested = leaveRequested || mappedInput.isPressed(MappedInputManager::Button::Back) ||
                   mappedInput.wasPressed(MappedInputManager::Button::Back) || mappedInput.wasHomeGesture();
  if (leaveRequested) return true;

  // The app also uploads its own list of books, which is not worth showing.
  const auto& upload = webServer->upload;
  if (!upload.file || !FsHelpers::hasEpubExtension(upload.fileName)) return false;
  if (!status.receiving) {
    status.receiving = true;
    status.book = upload.fileName.c_str();
    completedBefore = upload.completed;
  }
  status.bytes = upload.size;
  statusChanged = true;
  showStatus();
  return false;
}

void ArchiveWirelessActivity::onUploadEnd() {
  status.receiving = false;
  if (webServer->upload.completed != completedBefore) {
    ++status.count;
  } else {
    status.book.clear();
  }
  statusChanged = true;
}

void ArchiveWirelessActivity::showStatus() {
  if (!statusChanged || (lastRepaintAt != 0 && millis() - lastRepaintAt < REPAINT_MS)) return;
  {
    // Do not hold up an upload while the panel is still refreshing.
    RenderLock lock(RenderLock::Mode::Try);
    if (!lock.ownsLock()) return;
    shown = status;
  }
  statusChanged = false;
  lastRepaintAt = millis();
  requestUpdate(true);  // an upload holds loop(), so a deferred update would wait for its end
}

void ArchiveWirelessActivity::loop() {
  if (mappedInput.wasPressed(MappedInputManager::Button::Back)) leaveRequested = true;

  constexpr int MAX_ITERATIONS = 80;
  for (int i = 0; i < MAX_ITERATIONS && serving() && !leaveRequested; i++) {
    if ((i & 0x07) == 0) resetTaskWatchdogIfSubscribed();
    webServer->handleClient();
    if (status.receiving) onUploadEnd();
    if ((i & 0x0F) == 0x0F) yield();
  }

  showStatus();

  if (leaveRequested) finish();
}

void ArchiveWirelessActivity::drawStatus(int y) const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int x = metrics.contentSidePadding;
  const int width = renderer.getScreenWidth() - x * 2;
  const int lineHeight = renderer.getLineHeight(UI_10_FONT_ID);
  const auto line = [&](const std::string& text) {
    renderer.drawText(SMALL_FONT_ID, x, y,
                      renderer.truncatedText(SMALL_FONT_ID, text.c_str(), width, EpdFontFamily::REGULAR).c_str());
    y += lineHeight;
  };
  char text[64];

  if (shown.receiving) {
    line(tr(STR_CALIBRE_RECEIVING) + shown.book);
    snprintf(text, sizeof(text), "%.1f MB", static_cast<double>(shown.bytes) / (1024 * 1024));
    line(text);
  } else if (shown.count == 0) {
    line(tr(STR_ARCHIVE_WAITING));
  } else if (!shown.book.empty()) {
    line(tr(STR_CALIBRE_RECEIVED) + shown.book);
  }
  if (shown.count > 0) {
    snprintf(text, sizeof(text), tr(STR_ARCHIVE_COUNT_FORMAT), shown.count);
    line(text);
  }
}

void ArchiveWirelessActivity::render(RenderLock&&) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int pageWidth = renderer.getScreenWidth();
  const int pageHeight = renderer.getScreenHeight();
  const int lineHeight = renderer.getLineHeight(UI_10_FONT_ID);
  const int headingHeight = renderer.getTextHeight(UI_12_FONT_ID) + metrics.verticalSpacing * 2;
  const int setupY = metrics.topPadding + metrics.headerHeight + metrics.tabBarHeight + metrics.verticalSpacing * 4;
  const int instructionsY = setupY + headingHeight;
  const int statusY = instructionsY + lineHeight * 3 + metrics.verticalSpacing * 3;
  const int statusTop = statusY + headingHeight;
  const auto labels = mappedInput.mapLabels(tr(STR_EXIT), "", "", "");

  // Only the status changes while the screen stays open, so only that part is repainted.
  if (state == State::SERVER_RUNNING && serverScreenVisit == activityManager.visit()) {
    const int statusHeight = lineHeight * STATUS_LINES;
    renderer.fillRect(0, statusTop, pageWidth, statusHeight, false);
    drawStatus(statusTop);
    renderer.displayWindow(0, statusTop, pageWidth, statusHeight);
    return;
  }

  renderer.clearScreen();
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, tr(STR_ARCHIVE_WIRELESS));
  if (state == State::SERVER_RUNNING) {
    const int x = metrics.contentSidePadding;
    GUI.drawSubHeader(renderer, Rect{0, metrics.topPadding + metrics.headerHeight, pageWidth, metrics.tabBarHeight},
                      connectedSSID.c_str(), (std::string(tr(STR_IP_ADDRESS_PREFIX)) + connectedIP).c_str());
    renderer.drawText(UI_12_FONT_ID, x, setupY, tr(STR_CALIBRE_SETUP), true, EpdFontFamily::BOLD);
    renderer.drawText(SMALL_FONT_ID, x, instructionsY, tr(STR_ARCHIVE_INSTRUCTION_1));
    renderer.drawText(SMALL_FONT_ID, x, instructionsY + lineHeight, tr(STR_ARCHIVE_INSTRUCTION_2));
    renderer.drawText(SMALL_FONT_ID, x, instructionsY + lineHeight * 2, tr(STR_ARCHIVE_INSTRUCTION_3));
    renderer.drawText(UI_12_FONT_ID, x, statusY, tr(STR_CALIBRE_STATUS), true, EpdFontFamily::BOLD);
    drawStatus(statusTop);
  } else {
    const bool failed = state == State::ERROR;
    renderer.drawCenteredText(UI_12_FONT_ID, (pageHeight - lineHeight) / 2,
                              failed ? tr(STR_CONNECTION_FAILED) : tr(STR_LOADING), true,
                              failed ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR);
  }
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  serverScreenVisit = state == State::SERVER_RUNNING ? activityManager.visit() : 0;
  renderer.displayBuffer();
}
