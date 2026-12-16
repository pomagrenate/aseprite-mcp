// Aseprite MCP server (C++)
// Copyright (C) 2026  Igara Studio S.A.
//
// This program is distributed under the terms of
// the End-User License Agreement for Aseprite.

#include "src/mcp/mcp_server.h"

#include "json11.hpp"
#include "json_rpc.h"

namespace aseprite_mcp {

const char kServerInstructions[] =
    "Tools for drawing and animating pixel art in Aseprite. Sprites are "
    "small (16-64 px; a scene with a character needs 128 px or more): "
    "work in passes and check each one.\n"
    "1. Plan: write down the pixel box of each part (head, torso, legs, "
    "weapon) first; leave a 1-2 px margin.\n"
    "2. Silhouette in one flat color, then refine with draw_rows: rows of "
    "characters plus a colour legend, like ASCII art. Clean edges: equal "
    "steps on straight diagonals (1-1-1, 2-2-2), gradual steps on curves "
    "(1,2,3 not 1,3,1), no L-shaped doubles on 1 px lines, no lone pixels.\n"
    "3. Palette before color: 8-16 colors total; neighbouring materials "
    "must differ in lightness, not just hue.\n"
    "4. Flats, then shade from one light (top-left): highlight on the lit "
    "side, shadow on the far side and under overhangs.\n"
    "5. Objects sit fully on their surfaces, away from edges, and parts "
    "stay attached.\n"
    "6. After every pass: read_rows / get_composite_pixel to check your "
    "work, get_sprite_info for metadata, fix, repeat.\n"
    "7. Animate pose to pose: redraw each key pose on its own frame with "
    "the whole body involved and the feet on one ground line unless "
    "airborne; verify tags with get_sprite_info; export with "
    "export_animation / export_spritesheet.\n"
    "run_lua_script is the last resort for what no dedicated tool covers.";

namespace {

json11::Json HandleInitialize(const JsonRpcRequest& request) {
  json11::Json::object result;
  // Echo the client's protocol version when provided.
  std::string version = "2025-06-18";
  if (request.params.is_object()) {
    auto it = request.params.object_items().find("protocolVersion");
    if (it != request.params.object_items().end() &&
        it->second.type() == json11::Json::STRING)
      version = it->second.string_value();
  }
  result["protocolVersion"] = version;

  json11::Json::object capabilities;
  json11::Json::object tools;
  tools["listChanged"] = false;
  capabilities["tools"] = tools;
  result["capabilities"] = capabilities;

  json11::Json::object server_info;
  server_info["name"] = "aseprite-cpp";
  server_info["version"] = "0.1.0";
  result["serverInfo"] = server_info;
  result["instructions"] = kServerInstructions;
  return result;
}

json11::Json HandleToolsList(const ToolRegistry& registry) {
  json11::Json::array tools;
  for (const auto& def : registry.definitions()) {
    json11::Json::object tool;
    tool["name"] = def.name;
    tool["description"] = def.description;
    tool["inputSchema"] = def.input_schema;
    tools.push_back(tool);
  }
  json11::Json::object result;
  result["tools"] = tools;
  return result;
}

json11::Json MakeToolCallResult(const std::string& text, bool is_error) {
  json11::Json::object item;
  item["type"] = "text";
  item["text"] = text;
  json11::Json::object result;
  result["content"] = json11::Json::array({item});
  result["isError"] = is_error;
  return result;
}

json11::Json HandleToolsCall(const JsonRpcRequest& request,
                             const ToolRegistry& registry) {
  std::string name;
  json11::Json arguments = json11::Json::object();
  if (request.params.is_object()) {
    auto name_it = request.params.object_items().find("name");
    if (name_it != request.params.object_items().end() &&
        name_it->second.type() == json11::Json::STRING)
      name = name_it->second.string_value();
    auto args_it = request.params.object_items().find("arguments");
    if (args_it != request.params.object_items().end())
      arguments = args_it->second;
  }
  if (name.empty())
    return MakeToolCallResult("tools/call requires a tool name", true);

  ToolResult tool_result;
  std::string error_message;
  if (!registry.Call(name, arguments, &tool_result, &error_message))
    return MakeToolCallResult(error_message, true);
  return MakeToolCallResult(tool_result.text, tool_result.is_error);
}

}  // namespace

int RunMcpServer(std::istream& in, std::ostream& out,
                 const ToolRegistry& registry) {
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty())
      continue;

    JsonRpcRequest request;
    if (!ParseJsonRpcRequest(line, &request)) {
      std::string response =
          MakeParseErrorResponse("Parse error: invalid JSON-RPC message");
      out << response << '\n' << std::flush;
      continue;
    }

    if (request.is_notification) {
      // notifications/initialized and friends need no response.
      continue;
    }

    std::string response;
    if (request.method == "initialize") {
      response = MakeResultResponse(request, HandleInitialize(request));
    } else if (request.method == "ping") {
      response = MakeResultResponse(request, json11::Json::object());
    } else if (request.method == "tools/list") {
      response = MakeResultResponse(request, HandleToolsList(registry));
    } else if (request.method == "tools/call") {
      response =
          MakeResultResponse(request, HandleToolsCall(request, registry));
    } else {
      response = MakeErrorResponse(request, -32601,
                                   "Method not found: " + request.method);
    }
    out << response << '\n' << std::flush;
  }
  return 0;
}

}  // namespace aseprite_mcp
