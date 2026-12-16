// Aseprite MCP server (C++)
// Copyright (C) 2026  Igara Studio S.A.
//
// This program is distributed under the terms of
// the End-User License Agreement for Aseprite.

#include "src/mcp/tool_registry.h"

namespace aseprite_mcp {

void ToolRegistry::Add(std::string name,
                       std::string description,
                       json11::Json input_schema,
                       ToolHandler handler) {
  ToolDefinition def;
  def.name = std::move(name);
  def.description = std::move(description);
  def.input_schema = std::move(input_schema);
  def.handler = std::move(handler);
  definitions_.push_back(std::move(def));
}

bool ToolRegistry::Call(const std::string& name,
                        const json11::Json& arguments,
                        ToolResult* result,
                        std::string* error_message) const {
  for (const auto& def : definitions_) {
    if (def.name != name)
      continue;
    try {
      *result = def.handler(arguments);
      return true;
    } catch (const std::exception& e) {
      *error_message = e.what();
      return false;
    }
  }
  *error_message = "Unknown tool: " + name;
  return false;
}

}  // namespace aseprite_mcp
