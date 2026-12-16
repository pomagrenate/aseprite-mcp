// Aseprite
// Copyright (C) 2026  Igara Studio S.A.
//
// This program is distributed under the terms of
// the End-User License Agreement for Aseprite.

#ifdef HAVE_CONFIG_H
  #include "config.h"
#endif

#include "app/mcp/installer.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>

#include "base/fs.h"
#include "base/fstream_path.h"
#include "json11.hpp"

namespace app {
namespace {

#if LAF_WINDOWS
constexpr const char kMcpExecutableName[] = "aseprite-mcp.exe";
#else
constexpr const char kMcpExecutableName[] = "aseprite-mcp";
#endif

constexpr const char kServerName[] = "aseprite-cpp";

std::string ReadTextFile(const std::string& path, bool* ok) {
  std::ifstream in(FSTREAM_PATH(path), std::ifstream::binary);
  if (!in) {
    *ok = false;
    return {};
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  *ok = in.good() || in.eof();
  return ss.str();
}

bool WriteTextFile(const std::string& path, const std::string& content) {
  std::ofstream out(FSTREAM_PATH(path),
                    std::ofstream::binary | std::ofstream::trunc);
  if (!out)
    return false;
  out << content;
  return static_cast<bool>(out);
}

std::string HomeDirectory() {
#if LAF_WINDOWS
  const char* home = std::getenv("USERPROFILE");
#else
  const char* home = std::getenv("HOME");
#endif
  return home ? std::string(home) : std::string();
}

// Extracts (or creates) the "mcpServers" object from the root JSON,
// leaving every other top-level key untouched.
json11::Json::object GetOrCreateServers(json11::Json::object* root) {
  json11::Json::object servers;
  auto it = root->find("mcpServers");
  if (it != root->end() && it->second.is_object())
    servers = it->second.object_items();
  return servers;
}

}  // namespace

std::string FindAsepriteMcpExecutable() {
  const char* override_path = std::getenv("ASEPRITE_MCP_PATH");
  if (override_path && override_path[0] != '\0')
    return override_path;

  const std::string app_path = base::get_app_path();
  if (app_path.empty())
    return {};
  const std::string candidate = base::join_path(
      base::get_file_path(app_path), kMcpExecutableName);
  return base::is_file(candidate) ? candidate : std::string();
}

std::string McpConfigPath(McpInstallScope scope,
                          const std::string& project_dir) {
  if (scope == McpInstallScope::kUser) {
    const std::string home = HomeDirectory();
    if (home.empty())
      return {};
    return base::join_path(base::join_path(home, ".config"),
                           base::join_path("devin", "mcp_config.json"));
  }

  std::string dir = project_dir;
  if (dir.empty())
    dir = base::get_current_path();
  if (dir.empty())
    return {};
  return base::join_path(base::join_path(dir, ".devin"),
                         "mcp_config.local.json");
}

McpInstallResult InstallDevinMcpServer(McpInstallScope scope,
                                       const std::string& project_dir,
                                       const std::string& server_name,
                                       const std::string& exe_path) {
  McpInstallResult result;
  const std::string name =
      server_name.empty() ? std::string(kServerName) : server_name;

  if (exe_path.empty() || !base::is_file(exe_path)) {
    result.error = "aseprite-mcp executable not found at: " + exe_path;
    return result;
  }

  result.config_path = McpConfigPath(scope, project_dir);
  if (result.config_path.empty()) {
    result.error = "Could not resolve the devin config directory";
    return result;
  }

  // Parse the existing config (if any); refuse to clobber a file we
  // cannot understand.
  json11::Json::object root;
  const bool config_exists = base::is_file(result.config_path);
  if (config_exists) {
    bool read_ok = false;
    const std::string text = ReadTextFile(result.config_path, &read_ok);
    if (!read_ok) {
      result.error = "Cannot read existing config: " + result.config_path;
      return result;
    }
    if (!text.empty()) {
      std::string parse_err;
      const json11::Json json = json11::Json::parse(text, parse_err);
      if (!parse_err.empty()) {
        result.error = "Existing config is not valid JSON (" + parse_err +
                       "): " + result.config_path;
        return result;
      }
      if (!json.is_object()) {
        result.error = "Existing config is not a JSON object: " +
                       result.config_path;
        return result;
      }
      root = json.object_items();
    }
  }

  json11::Json::object servers = GetOrCreateServers(&root);

  json11::Json::object entry;
  entry["command"] = exe_path;
  entry["args"] = json11::Json::array();
  entry["transport"] = "stdio";
  servers[name] = json11::Json(entry);

  root["mcpServers"] = json11::Json(servers);
  const json11::Json out(root);

  // Back up the previous config before writing.
  if (config_exists) {
    result.backup_path = result.config_path + ".bak";
    std::error_code ec;
    std::filesystem::remove(result.backup_path, ec);
    try {
      std::filesystem::copy_file(result.config_path, result.backup_path,
                                 std::filesystem::copy_options::overwrite_existing);
    } catch (const std::filesystem::filesystem_error&) {
      result.backup_path.clear();
    }
  }

  const std::string dir = base::get_file_path(result.config_path);
  base::make_all_directories(dir);

  if (!WriteTextFile(result.config_path, out.dump() + "\n")) {
    result.error = "Failed to write config: " + result.config_path;
    return result;
  }

  result.success = true;
  result.message = "Registered MCP server '" + name + "' -> " +
                   exe_path + "\nConfig: " + result.config_path;
  if (!result.backup_path.empty())
    result.message += "\nBackup: " + result.backup_path;
  result.message +=
      "\nRestart devin-cli (or start a new session) for the server to "
      "be picked up.";
  return result;
}

}  // namespace app
