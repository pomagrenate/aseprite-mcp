// Aseprite MCP server (C++)
// Copyright (C) 2026  Igara Studio S.A.
//
// This program is distributed under the terms of
// the End-User License Agreement for Aseprite.

#ifndef SRC_MCP_TOOL_REGISTRY_H_
#define SRC_MCP_TOOL_REGISTRY_H_
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "json11.hpp"

namespace aseprite_mcp {

// Result of a single tools/call invocation. When is_error is true the
// text is reported to the client as an MCP tool error.
struct ToolResult {
  bool is_error = false;
  std::string text;
};

using ToolHandler = std::function<ToolResult(const json11::Json& args)>;

// Static description of one MCP tool: schema + handler.
struct ToolDefinition {
  std::string name;
  std::string description;
  json11::Json input_schema;
  ToolHandler handler;
};

// Registry of all tools exposed over MCP. Handlers run on the single
// stdio thread; each one blocks on an aseprite --batch subprocess.
class ToolRegistry {
 public:
  void Add(std::string name,
           std::string description,
           json11::Json input_schema,
           ToolHandler handler);

  const std::vector<ToolDefinition>& definitions() const {
    return definitions_;
  }

  // Dispatches one tools/call. Returns false and fills error_message
  // for unknown tools or handler exceptions; ToolResult::is_error
  // carries application-level failures (bad args, Lua ERROR: lines).
  bool Call(const std::string& name,
            const json11::Json& arguments,
            ToolResult* result,
            std::string* error_message) const;

 private:
  std::vector<ToolDefinition> definitions_;
};

// Registers the v1 tool set (sprite inspection, rows/pixels, slices,
// frames/tags, palette, export, Lua escape hatch).
void RegisterCoreTools(ToolRegistry* registry);

}  // namespace aseprite_mcp

#endif  // SRC_MCP_TOOL_REGISTRY_H_
