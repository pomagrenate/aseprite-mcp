// Aseprite MCP server (C++)
// Copyright (C) 2026  Igara Studio S.A.
//
// This program is distributed under the terms of
// the End-User License Agreement for Aseprite.

#ifndef SRC_MCP_LUA_H_
#define SRC_MCP_LUA_H_
#pragma once

#include <string>

namespace aseprite_mcp {

// Escapes a string for safe embedding inside a Lua double-quoted
// string literal.
std::string LuaEscape(const std::string& value);

// Rejects parent-directory traversal in a user-supplied path.
// Returns an error message, or an empty string when the path is safe.
std::string RejectTraversal(const std::string& path);

// Shared Lua snippets prepended to generated batch scripts. Scripts
// signal failure by printing "ERROR:<message>" to stdout.
extern const char kFindLayerLua[];
extern const char kIsolateLayerLua[];
extern const char kNormalizeCelLua[];
extern const char kPSetLua[];
extern const char kFlattenFrameLua[];

}  // namespace aseprite_mcp

#endif  // SRC_MCP_LUA_H_
