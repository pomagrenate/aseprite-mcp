// Aseprite MCP server (C++)
// Copyright (C) 2026  Igara Studio S.A.
//
// This program is distributed under the terms of
// the End-User License Agreement for Aseprite.

#include <iostream>

#include "mcp_server.h"
#include "tool_registry.h"

int main() {
  aseprite_mcp::ToolRegistry registry;
  aseprite_mcp::RegisterCoreTools(&registry);
  return aseprite_mcp::RunMcpServer(std::cin, std::cout, registry);
}
