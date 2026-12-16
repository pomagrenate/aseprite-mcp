// Aseprite MCP server (C++)
// Copyright (C) 2026  Igara Studio S.A.
//
// This program is distributed under the terms of
// the End-User License Agreement for Aseprite.

#include <string>

#include "json11.hpp"
#include "lua.h"
#include "src/mcp/tool_args.h"
#include "src/mcp/tool_registry.h"

namespace aseprite_mcp {
namespace {

// Returns true and sets *value when key exists in args as a number.
// Used for optional integer arguments (Python `int | None` / defaults).
bool HasIntArg(const json11::Json& args,
               const char* key,
               int* value) {
  if (!args.is_object())
    return false;
  auto it = args.object_items().find(key);
  if (it == args.object_items().end() || !it->second.is_number())
    return false;
  *value = it->second.int_value();
  return true;
}

ToolResult AddFrames(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  int count = ArgInt(args, "count");
  int duration_ms = 0;
  bool has_duration = HasIntArg(args, "duration_ms", &duration_ms);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (count < 1)
    return Err("Count must be >= 1");

  std::string duration_line;
  if (has_duration && duration_ms > 0)
    duration_line = "        spr.frames[#spr.frames].duration = " +
                    std::to_string(duration_ms) + " / 1000.0\n";

  std::string script =
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "app.transaction(function()\n"
      "    for i = 1, " + std::to_string(count) + " do\n"
      "        spr:newFrame()\n" +
      duration_line +
      "    end\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Added " + std::to_string(count) + " frames to " +
                        filename);
}

ToolResult DeleteFrame(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  int frame_index = ArgInt(args, "frame_index");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::string script =
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "local idx = " + std::to_string(frame_index) + "\n"
      "if idx < 1 or idx > #spr.frames then print(\"ERROR:Frame index out of range\") return end\n"
      "if #spr.frames <= 1 then print(\"ERROR:Cannot delete the only frame\") return end\n"
      "\n"
      "app.transaction(function()\n"
      "    spr:deleteFrame(spr.frames[idx])\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Frame " + std::to_string(frame_index) +
                        " deleted from " + filename);
}

ToolResult DuplicateFrameRange(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  int start_frame = ArgInt(args, "start_frame");
  int end_frame = ArgInt(args, "end_frame");
  int times = ArgInt(args, "times", 1);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (times < 1)
    return Err("Times must be >= 1");

  std::string script =
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "local start_idx = " + std::to_string(start_frame) + "\n"
      "local end_idx = " + std::to_string(end_frame) + "\n"
      "local times = " + std::to_string(times) + "\n"
      "if start_idx < 1 or end_idx > #spr.frames or start_idx > end_idx then\n"
      "    print(\"ERROR:Frame range out of bounds\") return\n"
      "end\n"
      "if times < 1 then print(\"ERROR:Times must be >= 1\") return end\n"
      "\n"
      "app.transaction(function()\n"
      "    for t = 1, times do\n"
      "        for fi = start_idx, end_idx do\n"
      "            app.activeFrame = spr.frames[#spr.frames]\n"
      "            local new_frame = spr:newFrame()\n"
      "            for _, layer in ipairs(spr.layers) do\n"
      "                if not layer.isGroup then\n"
      "                    local cel = layer:cel(spr.frames[fi])\n"
      "                    if cel then\n"
      "                        local img = cel.image:clone()\n"
      "                        spr:newCel(layer, new_frame, img, cel.position)\n"
      "                    end\n"
      "                end\n"
      "            end\n"
      "        end\n"
      "    end\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Duplicated frames " + std::to_string(start_frame) +
                        "-" + std::to_string(end_frame) + " (x" +
                        std::to_string(times) + ") in " + filename);
}

ToolResult PropagateCels(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  int source_frame = ArgInt(args, "source_frame");
  int start_frame = ArgInt(args, "start_frame");
  int end_frame = ArgInt(args, "end_frame");
  bool replace = ArgBool(args, "replace", true);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::vector<std::string> layer_names;
  if (args.is_object()) {
    auto it = args.object_items().find("layer_names");
    if (it != args.object_items().end() &&
        it->second.type() == json11::Json::ARRAY)
      for (const auto& item : it->second.array_items())
        if (item.type() == json11::Json::STRING)
          layer_names.push_back(item.string_value());
  }
  if (layer_names.empty())
    return Err("Layer names list cannot be empty");

  std::string layers_lua = "{";
  for (size_t i = 0; i < layer_names.size(); ++i) {
    if (i > 0)
      layers_lua += ",";
    layers_lua += "\"" + LuaEscape(layer_names[i]) + "\"";
  }
  layers_lua += "}";

  std::string script =
      std::string(kFindLayerLua) +
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "local src_idx = " + std::to_string(source_frame) + "\n"
      "local start_idx = " + std::to_string(start_frame) + "\n"
      "local end_idx = " + std::to_string(end_frame) + "\n"
      "if src_idx < 1 or src_idx > #spr.frames then print(\"ERROR:Source frame out of range\") return end\n"
      "if start_idx < 1 or end_idx > #spr.frames or start_idx > end_idx then\n"
      "    print(\"ERROR:Frame range out of bounds\") return\n"
      "end\n"
      "\n"
      "local name_list = " + layers_lua + "\n"
      "local targets = {}\n"
      "for _, name in ipairs(name_list) do\n"
      "    local m = find_layer(spr, name)\n"
      "    if m then table.insert(targets, m) end\n"
      "end\n"
      "if #targets == 0 then print(\"ERROR:No layers found\") return end\n"
      "\n"
      "app.transaction(function()\n"
      "    for fi = start_idx, end_idx do\n"
      "        if fi ~= src_idx then\n"
      "            local dst_frame = spr.frames[fi]\n"
      "            for _, layer in ipairs(targets) do\n"
      "                local src_cel = layer:cel(spr.frames[src_idx])\n"
      "                if src_cel then\n"
      "                    local dst_cel = layer:cel(dst_frame)\n"
      "                    if dst_cel and " +
      std::string(replace ? "true" : "false") + " then\n"
      "                        spr:deleteCel(dst_cel)\n"
      "                        dst_cel = nil\n"
      "                    end\n"
      "                    if not dst_cel then\n"
      "                        local img = src_cel.image:clone()\n"
      "                        spr:newCel(layer, dst_frame, img, src_cel.position)\n"
      "                    end\n"
      "                end\n"
      "            end\n"
      "        end\n"
      "    end\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  std::string layer_list;
  for (size_t i = 0; i < layer_names.size(); ++i) {
    if (i > 0)
      layer_list += ", ";
    layer_list += layer_names[i];
  }
  return RunChecked(script, filename,
                    "Propagated cels from frame " +
                        std::to_string(source_frame) + " to frames " +
                        std::to_string(start_frame) + "-" +
                        std::to_string(end_frame) + " for layers " +
                        layer_list + " in " + filename);
}

ToolResult PropagateFrameToRange(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  int source_frame = ArgInt(args, "source_frame");
  int start_frame = ArgInt(args, "start_frame");
  int end_frame = ArgInt(args, "end_frame");
  bool overwrite = ArgBool(args, "overwrite", true);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::string script =
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "local src_idx = " + std::to_string(source_frame) + "\n"
      "local start_idx = " + std::to_string(start_frame) + "\n"
      "local end_idx = " + std::to_string(end_frame) + "\n"
      "if src_idx < 1 or src_idx > #spr.frames then print(\"ERROR:Source frame out of range\") return end\n"
      "if start_idx < 1 or end_idx > #spr.frames or start_idx > end_idx then\n"
      "    print(\"ERROR:Frame range out of bounds\") return\n"
      "end\n"
      "\n"
      "app.transaction(function()\n"
      "    for fi = start_idx, end_idx do\n"
      "        if fi ~= src_idx then\n"
      "            local dst_frame = spr.frames[fi]\n"
      "            if " + std::string(overwrite ? "true" : "false") + " then\n"
      "                for _, layer in ipairs(spr.layers) do\n"
      "                    if not layer.isGroup then\n"
      "                        local dst_cel = layer:cel(dst_frame)\n"
      "                        if dst_cel then spr:deleteCel(dst_cel) end\n"
      "                    end\n"
      "                end\n"
      "            end\n"
      "            for _, layer in ipairs(spr.layers) do\n"
      "                if not layer.isGroup then\n"
      "                    local src_cel = layer:cel(spr.frames[src_idx])\n"
      "                    if src_cel then\n"
      "                        local img = src_cel.image:clone()\n"
      "                        spr:newCel(layer, dst_frame, img, src_cel.position)\n"
      "                    end\n"
      "                end\n"
      "            end\n"
      "        end\n"
      "    end\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Propagated frame " + std::to_string(source_frame) +
                        " to frames " + std::to_string(start_frame) + "-" +
                        std::to_string(end_frame) + " in " + filename);
}

ToolResult CopyFrame(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  int source_frame = ArgInt(args, "source_frame");
  int target_frame = 0;
  bool has_target = HasIntArg(args, "target_frame", &target_frame);
  bool overwrite = ArgBool(args, "overwrite", true);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::string target_idx = has_target ? std::to_string(target_frame) : "nil";
  std::string script =
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "local src_idx = " + std::to_string(source_frame) + "\n"
      "if src_idx < 1 or src_idx > #spr.frames then print(\"ERROR:Source frame out of range\") return end\n"
      "\n"
      "local dst_idx = " + target_idx + "\n"
      "app.transaction(function()\n"
      "    local dst_frame = nil\n"
      "    if dst_idx == nil then\n"
      "        dst_frame = spr:newFrame()\n"
      "    else\n"
      "        if dst_idx < 1 or dst_idx > #spr.frames then return end\n"
      "        dst_frame = spr.frames[dst_idx]\n"
      "        if " + std::string(overwrite ? "true" : "false") + " then\n"
      "            for _, layer in ipairs(spr.layers) do\n"
      "                if not layer.isGroup then\n"
      "                    local cel = layer:cel(dst_frame)\n"
      "                    if cel then spr:deleteCel(cel) end\n"
      "                end\n"
      "            end\n"
      "        end\n"
      "    end\n"
      "\n"
      "    for _, layer in ipairs(spr.layers) do\n"
      "        if not layer.isGroup then\n"
      "            local cel = layer:cel(spr.frames[src_idx])\n"
      "            if cel then\n"
      "                local img = cel.image:clone()\n"
      "                spr:newCel(layer, dst_frame, img, cel.position)\n"
      "            end\n"
      "        end\n"
      "    end\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  if (!has_target)
    return RunChecked(script, filename,
                      "Frame " + std::to_string(source_frame) +
                          " copied to new frame in " + filename);
  return RunChecked(script, filename,
                    "Frame " + std::to_string(source_frame) +
                        " copied to frame " +
                        std::to_string(target_frame) + " in " + filename);
}

ToolResult CopyCel(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int source_frame = ArgInt(args, "source_frame");
  int target_frame = ArgInt(args, "target_frame");
  bool replace = ArgBool(args, "replace", true);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::string script =
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "local src_idx = " + std::to_string(source_frame) + "\n"
      "local dst_idx = " + std::to_string(target_frame) + "\n"
      "if src_idx < 1 or src_idx > #spr.frames then print(\"ERROR:Source frame out of range\") return end\n"
      "if dst_idx < 1 or dst_idx > #spr.frames then print(\"ERROR:Target frame out of range\") return end\n"
      "\n"
      + std::string(kFindLayerLua) +
      "local target = find_layer(spr, \"" + LuaEscape(layer_name) + "\")\n"
      "if not target then print(\"ERROR:Layer not found\") return end\n"
      "\n"
      "app.transaction(function()\n"
      "    local src = target:cel(spr.frames[src_idx])\n"
      "    if not src then return end\n"
      "    local dst = target:cel(spr.frames[dst_idx])\n"
      "    if dst and " + std::string(replace ? "true" : "false") + " then\n"
      "        spr:deleteCel(dst)\n"
      "        dst = nil\n"
      "    end\n"
      "    if not dst then\n"
      "        local img = src.image:clone()\n"
      "        spr:newCel(target, spr.frames[dst_idx], img, src.position)\n"
      "    end\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Cel copied on '" + layer_name + "' from frame " +
                        std::to_string(source_frame) + " to " +
                        std::to_string(target_frame) + " in " + filename);
}

ToolResult CreateCel(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index");
  int x = ArgInt(args, "x");
  int y = ArgInt(args, "y");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::string script =
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "local idx = " + std::to_string(frame_index) + "\n"
      "if idx < 1 or idx > #spr.frames then print(\"ERROR:Frame index out of range\") return end\n"
      "\n"
      + std::string(kFindLayerLua) +
      "local target = find_layer(spr, \"" + LuaEscape(layer_name) + "\")\n"
      "if not target then print(\"ERROR:Layer not found\") return end\n"
      "\n"
      "app.transaction(function()\n"
      "    local frame = spr.frames[idx]\n"
      "    local cel = target:cel(frame)\n"
      "    if cel then return end\n"
      "    local img = Image(spr.width, spr.height, spr.colorMode)\n"
      "    spr:newCel(target, frame, img, Point(" + std::to_string(x) +
      ", " + std::to_string(y) + "))\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Cel created on '" + layer_name + "' frame " +
                        std::to_string(frame_index) + " in " + filename);
}

ToolResult ClearCel(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::string script =
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "local idx = " + std::to_string(frame_index) + "\n"
      "if idx < 1 or idx > #spr.frames then print(\"ERROR:Frame index out of range\") return end\n"
      "\n"
      + std::string(kFindLayerLua) +
      "local target = find_layer(spr, \"" + LuaEscape(layer_name) + "\")\n"
      "if not target then print(\"ERROR:Layer not found\") return end\n"
      "\n"
      "app.transaction(function()\n"
      "    local frame = spr.frames[idx]\n"
      "    local cel = target:cel(frame)\n"
      "    if cel then\n"
      "        spr:deleteCel(cel)\n"
      "    end\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Cel cleared on '" + layer_name + "' frame " +
                        std::to_string(frame_index) + " in " + filename);
}

ToolResult SetCelPosition(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index");
  int x = ArgInt(args, "x");
  int y = ArgInt(args, "y");
  bool create_if_missing = ArgBool(args, "create_if_missing");
  int source_frame_index = 0;
  bool has_source =
      HasIntArg(args, "source_frame_index", &source_frame_index);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::string source_idx =
      has_source ? std::to_string(source_frame_index) : "nil";
  std::string script =
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      + std::string(kFindLayerLua) +
      "local target_layer = find_layer(spr, \"" + LuaEscape(layer_name) +
      "\")\n"
      "if not target_layer then print(\"ERROR:Layer not found\") return end\n"
      "\n"
      "local idx = " + std::to_string(frame_index) + "\n"
      "if idx < 1 or idx > #spr.frames then\n"
      "    print(\"ERROR:Frame index out of range\") return\n"
      "end\n"
      "\n"
      "app.transaction(function()\n"
      "    local frame = spr.frames[idx]\n"
      "    local cel = target_layer:cel(frame)\n"
      "    if not cel and " +
      std::string(create_if_missing ? "true" : "false") + " then\n"
      "        local source_frame = " + source_idx + "\n"
      "        if source_frame == nil then\n"
      "            source_frame = idx\n"
      "        end\n"
      "        if source_frame < 1 or source_frame > #spr.frames then\n"
      "            return\n"
      "        end\n"
      "        local source_cel = target_layer:cel(spr.frames[source_frame])\n"
      "        if source_cel then\n"
      "            local img = source_cel.image:clone()\n"
      "            cel = spr:newCel(target_layer, frame, img, source_cel.position)\n"
      "        else\n"
      "            local img = Image(spr.width, spr.height, spr.colorMode)\n"
      "            cel = spr:newCel(target_layer, frame, img, Point(0, 0))\n"
      "        end\n"
      "    end\n"
      "    if not cel then return end\n"
      "    cel.position = Point(" + std::to_string(x) + ", " +
      std::to_string(y) + ")\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Cel position set to (" + std::to_string(x) + ", " +
                        std::to_string(y) + ") on '" + layer_name +
                        "' frame " + std::to_string(frame_index) + " in " +
                        filename);
}

ToolResult SetCelOpacity(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int frame_index = ArgInt(args, "frame_index");
  int opacity = ArgInt(args, "opacity");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (opacity < 0 || opacity > 255)
    return Err("Opacity must be between 0 and 255");

  std::string script =
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      "local idx = " + std::to_string(frame_index) + "\n"
      "if idx < 1 or idx > #spr.frames then print(\"ERROR:Frame index out of range\") return end\n"
      "\n"
      + std::string(kFindLayerLua) +
      "local target = find_layer(spr, \"" + LuaEscape(layer_name) + "\")\n"
      "if not target then print(\"ERROR:Layer not found\") return end\n"
      "\n"
      "local cel = target:cel(spr.frames[idx])\n"
      "if not cel then print(\"ERROR:No cel at that layer/frame\") return end\n"
      "\n"
      "app.transaction(function()\n"
      "    cel.opacity = " + std::to_string(opacity) + "\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Cel opacity set to " + std::to_string(opacity) +
                        " on '" + layer_name + "' frame " +
                        std::to_string(frame_index) + " in " + filename);
}

ToolResult OffsetCelPositions(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int start_frame = ArgInt(args, "start_frame");
  int end_frame = ArgInt(args, "end_frame");
  int dx = ArgInt(args, "dx");
  int dy = ArgInt(args, "dy");
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;

  std::string script =
      "local spr = app.activeSprite\n"
      "if not spr then print(\"ERROR:No active sprite\") return end\n"
      "\n"
      + std::string(kFindLayerLua) +
      "local target_layer = find_layer(spr, \"" + LuaEscape(layer_name) +
      "\")\n"
      "if not target_layer then print(\"ERROR:Layer not found\") return end\n"
      "\n"
      "local start_idx = " + std::to_string(start_frame) + "\n"
      "local end_idx = " + std::to_string(end_frame) + "\n"
      "if start_idx < 1 or end_idx > #spr.frames or start_idx > end_idx then\n"
      "    print(\"ERROR:Frame range out of bounds\") return\n"
      "end\n"
      "\n"
      "app.transaction(function()\n"
      "    for fi = start_idx, end_idx do\n"
      "        local frame = spr.frames[fi]\n"
      "        local cel = target_layer:cel(frame)\n"
      "        if cel then\n"
      "            local pos = cel.position\n"
      "            cel.position = Point(pos.x + " + std::to_string(dx) +
      ", pos.y + " + std::to_string(dy) + ")\n"
      "        end\n"
      "    end\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Offset cel positions by (" + std::to_string(dx) +
                        ", " + std::to_string(dy) + ") on '" +
                        layer_name + "' frames " +
                        std::to_string(start_frame) + "-" +
                        std::to_string(end_frame) + " in " + filename);
}

}  // namespace

void RegisterFrameTools(ToolRegistry* registry) {
  registry->Add(
      "add_frames",
      "Add multiple frames to a sprite and optionally set their duration.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"count", SchemaProp("integer", "Number of frames to add")},
                  {"duration_ms",
                   SchemaProp("integer",
                              "Optional duration per new frame in ms")}},
                 {"filename", "count"}),
      AddFrames);

  registry->Add(
      "delete_frame",
      "Delete a frame by index (1-based).",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"frame_index",
                   SchemaProp("integer", "Frame index starting at 1")}},
                 {"filename", "frame_index"}),
      DeleteFrame);

  registry->Add(
      "duplicate_frame_range",
      "Duplicate a frame range and append copies to the end.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"start_frame",
                   SchemaProp("integer", "Starting frame index (1-based)")},
                  {"end_frame",
                   SchemaProp("integer",
                              "Ending frame index (1-based, inclusive)")},
                  {"times",
                   SchemaProp("integer", "Copies to append (default: 1)")}},
                 {"filename", "start_frame", "end_frame"}),
      DuplicateFrameRange);

  registry->Add(
      "propagate_cels",
      "Copy cels from a source frame to a frame range for specific layers.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_names",
                   SchemaProp("array", "Layer names to copy cels on")},
                  {"source_frame",
                   SchemaProp("integer", "Frame index to copy from")},
                  {"start_frame",
                   SchemaProp("integer", "Start frame index (1-based)")},
                  {"end_frame",
                   SchemaProp("integer",
                              "End frame index (1-based, inclusive)")},
                  {"replace",
                   SchemaProp("boolean", "Overwrite existing cels")}},
                 {"filename", "layer_names", "source_frame", "start_frame",
                  "end_frame"}),
      PropagateCels);

  registry->Add(
      "propagate_frame_to_range",
      "Copy all layers' cels from a source frame to a range of frames.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"source_frame",
                   SchemaProp("integer", "Frame index to copy from")},
                  {"start_frame",
                   SchemaProp("integer", "Start frame index (1-based)")},
                  {"end_frame",
                   SchemaProp("integer",
                              "End frame index (1-based, inclusive)")},
                  {"overwrite",
                   SchemaProp("boolean", "Overwrite existing cels")}},
                 {"filename", "source_frame", "start_frame", "end_frame"}),
      PropagateFrameToRange);

  registry->Add(
      "copy_frame",
      "Copy all cels from a source frame to a target frame (or append a new "
      "frame when target_frame is omitted).",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"source_frame",
                   SchemaProp("integer", "Frame index to copy from")},
                  {"target_frame",
                   SchemaProp("integer",
                              "Optional target frame index (append if absent)")},
                  {"overwrite",
                   SchemaProp("boolean", "Overwrite target frame cels")}},
                 {"filename", "source_frame"}),
      CopyFrame);

  registry->Add(
      "copy_cel",
      "Copy a cel from one frame to another on a layer.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Layer name")},
                  {"source_frame",
                   SchemaProp("integer", "Source frame index (1-based)")},
                  {"target_frame",
                   SchemaProp("integer", "Target frame index (1-based)")},
                  {"replace",
                   SchemaProp("boolean", "Replace existing target cel")}},
                 {"filename", "layer_name", "source_frame", "target_frame"}),
      CopyCel);

  registry->Add(
      "create_cel",
      "Create an empty cel on a layer/frame at the given position.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Layer name")},
                  {"frame_index",
                   SchemaProp("integer", "Frame index starting at 1")},
                  {"x", SchemaProp("integer", "Cel X position")},
                  {"y", SchemaProp("integer", "Cel Y position")}},
                 {"filename", "layer_name", "frame_index"}),
      CreateCel);

  registry->Add(
      "clear_cel",
      "Delete a cel on a layer/frame.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Layer name")},
                  {"frame_index",
                   SchemaProp("integer", "Frame index starting at 1")}},
                 {"filename", "layer_name", "frame_index"}),
      ClearCel);

  registry->Add(
      "set_cel_position",
      "Set a cel's position on a layer/frame, optionally creating it.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Layer name")},
                  {"frame_index",
                   SchemaProp("integer", "Frame index starting at 1")},
                  {"x", SchemaProp("integer", "Cel X position")},
                  {"y", SchemaProp("integer", "Cel Y position")},
                  {"create_if_missing",
                   SchemaProp("boolean", "Create cel if it does not exist")},
                  {"source_frame_index",
                   SchemaProp("integer",
                              "Optional frame to copy the cel image from")}},
                 {"filename", "layer_name", "frame_index", "x", "y"}),
      SetCelPosition);

  registry->Add(
      "set_cel_opacity",
      "Set the opacity of a single cel (0-255).",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Layer name")},
                  {"frame_index",
                   SchemaProp("integer", "Frame index starting at 1")},
                  {"opacity", SchemaProp("integer", "Opacity 0-255")}},
                 {"filename", "layer_name", "frame_index", "opacity"}),
      SetCelOpacity);

  registry->Add(
      "offset_cel_positions",
      "Offset cel positions by a delta across a frame range.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Layer name")},
                  {"start_frame",
                   SchemaProp("integer", "Start frame index (1-based)")},
                  {"end_frame",
                   SchemaProp("integer",
                              "End frame index (1-based, inclusive)")},
                  {"dx", SchemaProp("integer", "X delta in pixels")},
                  {"dy", SchemaProp("integer", "Y delta in pixels")}},
                 {"filename", "layer_name", "start_frame", "end_frame", "dx",
                  "dy"}),
      OffsetCelPositions);
}

}  // namespace aseprite_mcp
