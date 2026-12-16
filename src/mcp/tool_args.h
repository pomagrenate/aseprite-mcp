// Aseprite MCP server (C++)
// Copyright (C) 2026  Igara Studio S.A.
//
// This program is distributed under the terms of
// the End-User License Agreement for Aseprite.

#ifndef SRC_MCP_TOOL_ARGS_H_
#define SRC_MCP_TOOL_ARGS_H_
#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "aseprite_process.h"
#include "json11.hpp"
#include "src/mcp/tool_registry.h"

namespace aseprite_mcp {

// ---- Argument accessors -------------------------------------------------
// All helpers return a fallback when the key is absent or has the wrong
// JSON type; handlers validate required arguments explicitly.

inline std::string ArgString(const json11::Json& args,
                             const char* key,
                             const std::string& fallback = "") {
  if (!args.is_object())
    return fallback;
  auto it = args.object_items().find(key);
  if (it == args.object_items().end() ||
      it->second.type() != json11::Json::STRING)
    return fallback;
  return it->second.string_value();
}

inline int ArgInt(const json11::Json& args,
                  const char* key,
                  int fallback = 0) {
  if (!args.is_object())
    return fallback;
  auto it = args.object_items().find(key);
  if (it == args.object_items().end() ||
      !it->second.is_number())
    return fallback;
  return it->second.int_value();
}

inline double ArgDouble(const json11::Json& args,
                        const char* key,
                        double fallback = 0.0) {
  if (!args.is_object())
    return fallback;
  auto it = args.object_items().find(key);
  if (it == args.object_items().end() ||
      !it->second.is_number())
    return fallback;
  return it->second.number_value();
}

inline bool ArgBool(const json11::Json& args,
                    const char* key,
                    bool fallback = false) {
  if (!args.is_object())
    return fallback;
  auto it = args.object_items().find(key);
  if (it == args.object_items().end() ||
      it->second.type() != json11::Json::BOOL)
    return fallback;
  return it->second.bool_value();
}

// ---- Schema builders ----------------------------------------------------
// Compact helpers to declare tool input schemas without json11 verbosity.

inline json11::Json SchemaProp(const char* type,
                               const char* description = nullptr) {
  json11::Json::object prop;
  prop["type"] = type;
  if (description)
    prop["description"] = description;
  return prop;
}

inline json11::Json MakeSchema(
    std::initializer_list<std::pair<const char*, json11::Json>> properties,
    std::initializer_list<const char*> required = {}) {
  json11::Json::object schema;
  schema["type"] = "object";
  json11::Json::object props;
  for (const auto& p : properties)
    props[p.first] = p.second;
  schema["properties"] = props;
  if (required.size() > 0) {
    json11::Json::array req;
    for (const char* name : required)
      req.push_back(name);
    schema["required"] = req;
  }
  schema["additionalProperties"] = false;
  return schema;
}

// ---- Common helpers -----------------------------------------------------

inline ToolResult Err(const std::string& message) {
  return ToolResult{true, message};
}

inline ToolResult Ok(const std::string& message) {
  return ToolResult{false, message};
}

inline bool FileExists(const std::string& path) {
  std::error_code ec;
  return std::filesystem::exists(path, ec);
}

// Validates the shared "filename must exist" precondition used by most
// tools. Returns an error ToolResult when the check fails.
inline ToolResult RequireFile(const std::string& filename) {
  if (filename.empty())
    return Err("filename is required");
  if (!FileExists(filename))
    return Err("File " + filename + " not found");
  return ToolResult{};
}

// Parses "#RGB", "#RRGGBB" or "#RRGGBBAA" into r,g,b,a (alpha defaults
// to 255). Returns false on invalid input.
inline bool ParseHexColor(const std::string& value,
                          int* r,
                          int* g,
                          int* b,
                          int* a) {
  std::string h = value;
  if (!h.empty() && h.front() == '#')
    h.erase(h.begin());
  if (h.size() == 3 || h.size() == 4) {
    std::string expanded;
    for (char c : h) {
      expanded += c;
      expanded += c;
    }
    h = expanded;
  }
  if (h.size() != 6 && h.size() != 8)
    return false;
  auto hex = [](char c1, char c2) -> int {
    auto nib = [](char c) -> int {
      if (c >= '0' && c <= '9') return c - '0';
      if (c >= 'a' && c <= 'f') return c - 'a' + 10;
      if (c >= 'A' && c <= 'F') return c - 'A' + 10;
      return -1;
    };
    int hi = nib(c1), lo = nib(c2);
    return (hi < 0 || lo < 0) ? -1 : hi * 16 + lo;
  };
  int rr = hex(h[0], h[1]);
  int gg = hex(h[2], h[3]);
  int bb = hex(h[4], h[5]);
  int aa = h.size() == 8 ? hex(h[6], h[7]) : 255;
  if (rr < 0 || gg < 0 || bb < 0 || aa < 0)
    return false;
  *r = rr;
  *g = gg;
  *b = bb;
  *a = aa;
  return true;
}

// Runs a Lua batch script through the checked protocol (ERROR: lines
// become failures) and converts the outcome into a ToolResult.
inline ToolResult RunChecked(const std::string& script,
                             const std::string& filename,
                             const std::string& ok_message) {
  ProcessResult r = AsepriteProcess::RunLuaScriptChecked(script, filename, 0);
  if (!r.success)
    return Err("aseprite failed: " +
               (r.timed_out ? r.error : (r.error.empty() ? r.output : r.error)));
  return Ok(ok_message);
}

// Splits process output into lines.
inline std::vector<std::string> SplitLines(const std::string& text) {
  std::vector<std::string> lines;
  size_t pos = 0;
  while (pos <= text.size()) {
    size_t eol = text.find('\n', pos);
    std::string line = text.substr(
        pos, eol == std::string::npos ? std::string::npos : eol - pos);
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    lines.push_back(line);
    if (eol == std::string::npos)
      break;
    pos = eol + 1;
  }
  return lines;
}

}  // namespace aseprite_mcp

#endif  // SRC_MCP_TOOL_ARGS_H_
