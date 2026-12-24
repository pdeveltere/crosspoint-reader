#pragma once

#include <memory>
#include <string>

#include "activities/Activity.h"
#include "network/CrossPointWebServer.h"

/**
 * Receives books from the Peepee's Archive app. Runs the file transfer server
 * on the local Wi-Fi, where the app finds the reader by itself and uploads the
 * chosen books over HTTP. Shows what arrives.
 */
class ArchiveWirelessActivity final : public Activity {
 public:
  explicit ArchiveWirelessActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("ArchiveWireless", renderer, mappedInput) {}
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool skipLoopDelay() override { return serving(); }
  bool preventAutoSleep() override { return serving(); }

 private:
  enum class State { WIFI_SELECTION, SERVER_STARTING, SERVER_RUNNING, ERROR };

  State state = State::WIFI_SELECTION;
  std::unique_ptr<CrossPointWebServer> webServer;
  std::string connectedIP;
  std::string connectedSSID;

  struct Status {
    std::string book;  // the one that is arriving, or the last one that did
    size_t bytes = 0;
    int count = 0;
    bool receiving = false;
  };
  Status status;  // loop task only
  Status shown;   // copy for the render task, changed under RenderLock
  bool statusChanged = false;
  uint32_t completedBefore = 0;
  unsigned long lastRepaintAt = 0;
  bool leaveRequested = false;
  uint32_t serverScreenVisit = 0;

  bool serving() const { return webServer && webServer->isRunning(); }
  void startWebServer();
  // Runs for each received chunk, because an upload holds loop() until it
  // ends. Returns true to drop the upload.
  bool onUploadChunk();
  void onUploadEnd();
  // Shows a changed status, but not more often than the panel should repaint.
  void showStatus();
  void drawStatus(int y) const;
};
