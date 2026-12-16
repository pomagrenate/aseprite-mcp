// Aseprite MCP server (C++)
// Copyright (C) 2026  Igara Studio S.A.
//
// This program is distributed under the terms of
// the End-User License Agreement for Aseprite.

#ifndef SRC_MCP_MCP_SERVER_H_
#define SRC_MCP_MCP_SERVER_H_
#pragma once

#include <iostream>
#include <string>

#include "src/mcp/tool_registry.h"

namespace aseprite_mcp {

// Runs the MCP stdio loop: reads newline-delimited JSON-RPC messages
// from `in`, writes responses to `out`. Blocks until EOF on `in`.
// Never writes diagnostics to `out` — only protocol messages — so the
// client's stdio pipe stays clean.
int RunMcpServer(std::istream& in, std::ostream& out,
                 const ToolRegistry& registry);

// Short pixel-art guidance sent as MCP instructions on initialize.
extern const char kServerInstructions[];

}  // namespace aseprite_mcp

#endif  // SRC_MCP_MCP_SERVER_H_
