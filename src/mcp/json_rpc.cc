// Aseprite MCP server (C++)
// Copyright (C) 2026  Igara Studio S.A.
//
// This program is distributed under the terms of
// the End-User License Agreement for Aseprite.

#include "src/mcp/json_rpc.h"

namespace aseprite_mcp {

namespace {

json11::Json MakeErrorBody(int code, const std::string& message) {
  json11::Json::object error;
  error["code"] = code;
  error["message"] = message;
  json11::Json::object body;
  body["jsonrpc"] = "2.0";
  body["error"] = error;
  return body;
}

json11::Json MakeResultBody(const JsonRpcRequest& request,
                            const json11::Json& result) {
  json11::Json::object body;
  body["jsonrpc"] = "2.0";
  body["id"] = request.id;
  body["result"] = result;
  return body;
}

}  // namespace

bool ParseJsonRpcRequest(const std::string& line, JsonRpcRequest* out) {
  std::string err;
  json11::Json msg = json11::Json::parse(line, err);
  if (!err.empty() || msg.type() != json11::Json::OBJECT)
    return false;

  auto it = msg.object_items().find("method");
  if (it == msg.object_items().end() ||
      it->second.type() != json11::Json::STRING)
    return false;

  out->method = it->second.string_value();
  auto id_it = msg.object_items().find("id");
  out->is_notification =
      (id_it == msg.object_items().end());
  out->id = out->is_notification ? json11::Json() : id_it->second;

  auto params_it = msg.object_items().find("params");
  out->params = (params_it == msg.object_items().end())
                    ? json11::Json::object()
                    : params_it->second;
  return true;
}

std::string MakeResultResponse(const JsonRpcRequest& request,
                               const json11::Json& result) {
  return MakeResultBody(request, result).dump();
}

std::string MakeErrorResponse(const JsonRpcRequest& request,
                              int code,
                              const std::string& message) {
  json11::Json::object body;
  body["jsonrpc"] = "2.0";
  body["id"] = request.id;
  body["error"] = MakeErrorBody(code, message)["error"];
  return json11::Json(body).dump();
}

std::string MakeParseErrorResponse(const std::string& message) {
  json11::Json::object body;
  body["jsonrpc"] = "2.0";
  body["id"] = nullptr;
  body["error"] = MakeErrorBody(-32700, message)["error"];
  return json11::Json(body).dump();
}

}  // namespace aseprite_mcp
