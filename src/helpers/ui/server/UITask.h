#pragma once

#include <helpers/ui/BaseUITask.h>
#include <helpers/CommonCLI.h>

class UITask : public BaseUITask {
  unsigned long _next_read;
  int _prevBtnState;
  NodePrefs* _node_prefs;
  char _version_info[32];
  const char* _role_label;
  unsigned long _powering_off_at = 0;
  unsigned long _started_at = 0;

  // Optional extra home-screen lines (e.g. the test bot's counter and log).
  // `page` counts button clicks made while the display is on.
  int (*_extra_lines)(void* ctx, char lines[][24], int max, int page) = NULL;
  void* _extra_ctx = NULL;
  int _page = 0;

protected:
  long renderCurrScreen() override;

public:
  UITask(mesh::MainBoard* board, DisplayDriver* display) : BaseUITask(board, display) { _next_read = 0; }
  void begin(NodePrefs* node_prefs, const char* build_date, const char* firmware_version, const char* role_lbl);

  // When set and it returns lines, they replace the radio settings below the
  // node name on the home screen.
  void setExtraLines(int (*fn)(void* ctx, char lines[][24], int max, int page), void* ctx) { _extra_lines = fn; _extra_ctx = ctx; }
  // Turn the display on (as a button click would) and restart the auto-off timer.
  void wake();

  void loop() override;
};
