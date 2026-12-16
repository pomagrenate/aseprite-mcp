// Aseprite MCP server (C++)
// Copyright (C) 2026  Igara Studio S.A.
//
// This program is distributed under the terms of
// the End-User License Agreement for Aseprite.

#ifndef SRC_MCP_JSON_RPC_H_
#define SRC_MCP_JSON_RPC_H_
#pragma once

#include <string>

#include "json11.hpp"

namespace aseprite_mcp {

// A single decoded JSON-RPC 2.0 message received on the MCP stdio
// transport (newline-delimited JSON, one message per line).
struct JsonRpcRequest {
  // The raw "id" member (string or number). Empty Json means the
  // message is a notification and must not be answered.
  json11::Json id = json11::Json();
  bool is_notification = true;
  std::string method;
  json11::Json params = json11::Json();
};

// Parses one line of input. Returns false when the line is not valid
// JSON or does not carry a string "method" member.
bool ParseJsonRpcRequest(const std::string& line, JsonRpcRequest* out);

// Serializes a full JSON-RPC response line (without trailing newline).
std::string MakeResultResponse(const JsonRpcRequest& request,
                               const json11::Json& result);
std::string MakeErrorResponse(const JsonRpcRequest& request,
                              int code,
                              const std::string& message);

// Error response for messages whose id could not be determined.
std::string MakeParseErrorResponse(const std::string& message);

}  // namespace aseprite_mcp

#endif  // SRC_MCP_JSON_RPC_H_
