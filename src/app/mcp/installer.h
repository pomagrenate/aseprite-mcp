// Aseprite
// Copyright (C) 2026  Igara Studio S.A.
//
// This program is distributed under the terms of
// the End-User License Agreement for Aseprite.

#ifndef SRC_APP_MCP_INSTALLER_H_
#define SRC_APP_MCP_INSTALLER_H_
#pragma once

#include <string>

namespace app {

// Where the devin-cli MCP configuration is written.
enum class McpInstallScope {
  kProjectLocal,  // <project_dir>/.devin/mcp_config.local.json
  kUser,          // ~/.config/devin/mcp_config.json
};

// Outcome of an install attempt. On failure |error| carries a
// human-readable reason; |message| always summarizes what happened.
struct McpInstallResult {
  bool success = false;
  std::string config_path;
  std::string backup_path;
  std::string message;
  std::string error;
};

// Returns the absolute path of aseprite-mcp(.exe) located next to the
// running aseprite executable, or an empty string when the binary was
// not found. The ASEPRITE_MCP_PATH environment variable overrides the
// search location.
std::string FindAsepriteMcpExecutable();

// Returns the devin-cli config file path for the given scope.
// |project_dir| is only used for kProjectLocal; when empty the current
// working directory is used.
std::string McpConfigPath(McpInstallScope scope,
                          const std::string& project_dir);

// Registers |server_name| as a stdio MCP server pointing to
// |exe_path| inside the devin-cli config selected by |scope|. Existing
// servers are preserved; a pre-existing config file is backed up to
// "<config>.bak" before being rewritten.
McpInstallResult InstallDevinMcpServer(McpInstallScope scope,
                                       const std::string& project_dir,
                                       const std::string& server_name,
                                       const std::string& exe_path);

}  // namespace app

#endif  // SRC_APP_MCP_INSTALLER_H_
