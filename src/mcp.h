#pragma once
#include "common.h"

#include <functional>

namespace sc {

class Recorder;

// What the MCP server needs from the program around it (main.cpp): the
// recorder, a way to run code on the control window's thread, and the shared
// "成片" slot so that the panel and the tools never polish at the same time.
struct McpHost {
  Recorder* rec = nullptr;  // null: another KairoCap window owns recording (screenshots still work)
  std::function<bool()> prepare;  // on the window's thread before the first recording (installs the input hooks)
  std::function<void(const std::function<void()>&)> onUi;  // runs on the window's thread, waits
  std::function<bool()> beginPolish;                       // false: a polish is already running
  std::function<void(const std::wstring&)> polishStatus;   // the panel's status line while polishing
  std::function<void(const std::wstring&)> endPolish;      // the panel's line when done
  std::function<void()> stopped;  // stdin closed: the window saves what is recording and quits
  HWND panel = nullptr;           // the control window (its thread gets WM_APP stop notices)
  UINT stoppedMsg = 0;            // the message StopAsync posts when the recording is saved
};

// The Model Context Protocol over stdio (JSON-RPC 2.0, one message a line):
// screenshots, windows and displays, recording, polishing and the recorded
// sessions as tools. Blocks until stdin closes.
void McpServe(const McpHost& host);

}  // namespace sc
