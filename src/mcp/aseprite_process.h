// Aseprite MCP server (C++)
// Copyright (C) 2026  Igara Studio S.A.
//
// This program is distributed under the terms of
// the End-User License Agreement for Aseprite.

#ifndef SRC_MCP_ASEPRITE_PROCESS_H_
#define SRC_MCP_ASEPRITE_PROCESS_H_
#pragma once

#include <string>
#include <vector>

namespace aseprite_mcp {

// Outcome of spawning the aseprite CLI in --batch mode.
struct ProcessResult {
  bool success = false;  // True when the process exited with code 0.
  bool timed_out = false;
  std::string output;  // Captured stdout (script print() output lands here).
  std::string error;   // Captured stderr.
};

// Spawns `aseprite` subprocesses for MCP tool calls.
//
// Threading: Run() blocks the calling (stdio) thread until the child
// exits or the timeout fires; the child is killed on timeout so one
// stuck batch run cannot hang the MCP server forever. stdout/stderr
// are drained on helper threads so large Lua output cannot deadlock
// on a full pipe buffer.
class AsepriteProcess {
 public:
  // Resolves the aseprite executable: $ASEPRITE_PATH first, then a
  // sibling of this executable (the normal build/bin layout), then
  // PATH lookup. Returns an empty string when nothing is found.
  static std::string FindAsepritePath();

  // Runs `aseprite <args>` capturing stdout/stderr, killing the child
  // after timeout_ms. timeout_ms <= 0 falls back to the default
  // (ASEPRITE_TIMEOUT_SECONDS env, 60 s).
  static ProcessResult Run(const std::vector<std::string>& args,
                           int timeout_ms);

  // Writes `script` to a temporary .lua file and runs
  // `aseprite --batch [filename] --script <tmp>`. The temp file is
  // always removed before returning.
  static ProcessResult RunLuaScript(const std::string& script,
                                    const std::string& filename,
                                    int timeout_ms);

  // Same as RunLuaScript but scans stdout for a line starting with
  // "ERROR:" (the convention used by generated batch scripts, which
  // cannot affect the process exit code from Lua) and reports it as
  // a failure with the message after the prefix.
  static ProcessResult RunLuaScriptChecked(const std::string& script,
                                           const std::string& filename,
                                           int timeout_ms);
};

}  // namespace aseprite_mcp

#endif  // SRC_MCP_ASEPRITE_PROCESS_H_
