// Aseprite MCP server (C++)
// Copyright (C) 2026  Igara Studio S.A.
//
// This program is distributed under the terms of
// the End-User License Agreement for Aseprite.

#include <cctype>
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

std::string TrimLower(std::string s) {
  size_t begin = s.find_first_not_of(" \t\r\n");
  if (begin == std::string::npos)
    return "";
  size_t end = s.find_last_not_of(" \t\r\n");
  s = s.substr(begin, end - begin + 1);
  for (char& c : s)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

bool IsValidEasing(const std::string& easing) {
  return easing == "linear" || easing == "ease_in" ||
         easing == "ease_out" || easing == "ease_in_out" ||
         easing == "smoothstep";
}

// Lua snippet shared by the position/opacity tweens: fetches or creates
// the cel for `frame` on `target_layer`, copying from `source_frame`
// (nil -> start_idx) when create_missing_cels is enabled.
std::string MakeEnsureCelLua(const std::string& source_idx,
                             const std::string& create_flag) {
  return
      "            local frame = spr.frames[fi]\n"
      "            local cel = target_layer:cel(frame)\n"
      "            if not cel and " + create_flag + " then\n"
      "                local source_frame = " + source_idx + "\n"
      "                if source_frame == nil then\n"
      "                    source_frame = start_idx\n"
      "                end\n"
      "                local source_cel = target_layer:cel(spr.frames[source_frame])\n"
      "                if source_cel then\n"
      "                    local img = source_cel.image:clone()\n"
      "                    cel = spr:newCel(target_layer, frame, img, source_cel.position)\n"
      "                else\n"
      "                    local img = Image(spr.width, spr.height, spr.colorMode)\n"
      "                    cel = spr:newCel(target_layer, frame, img, Point(0, 0))\n"
      "                end\n"
      "            end\n";
}

ToolResult TweenCelPositions(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int start_frame = ArgInt(args, "start_frame");
  int end_frame = ArgInt(args, "end_frame");
  int start_x = ArgInt(args, "start_x");
  int start_y = ArgInt(args, "start_y");
  int end_x = ArgInt(args, "end_x");
  int end_y = ArgInt(args, "end_y");
  bool create_missing_cels = ArgBool(args, "create_missing_cels");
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
      "local start_idx = " + std::to_string(start_frame) + "\n"
      "local end_idx = " + std::to_string(end_frame) + "\n"
      "if start_idx < 1 or end_idx > #spr.frames or start_idx > end_idx then\n"
      "    print(\"ERROR:Frame range out of bounds\") return\n"
      "end\n"
      "\n"
      "local span = end_idx - start_idx\n"
      "app.transaction(function()\n"
      "    for fi = start_idx, end_idx do\n"
      "        local t = 0\n"
      "        if span > 0 then\n"
      "            t = (fi - start_idx) / span\n"
      "        end\n"
      "        local x = math.floor(" + std::to_string(start_x) + " + (" +
      std::to_string(end_x) + " - " + std::to_string(start_x) +
      ") * t + 0.5)\n"
      "        local y = math.floor(" + std::to_string(start_y) + " + (" +
      std::to_string(end_y) + " - " + std::to_string(start_y) +
      ") * t + 0.5)\n" +
      MakeEnsureCelLua(source_idx,
                       create_missing_cels ? "true" : "false") +
      "        if cel then\n"
      "            cel.position = Point(x, y)\n"
      "        end\n"
      "    end\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Tweened cel positions on '" + layer_name +
                        "' frames " + std::to_string(start_frame) + "-" +
                        std::to_string(end_frame) + " in " + filename);
}

ToolResult TweenCelPositionsEased(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int start_frame = ArgInt(args, "start_frame");
  int end_frame = ArgInt(args, "end_frame");
  int start_x = ArgInt(args, "start_x");
  int start_y = ArgInt(args, "start_y");
  int end_x = ArgInt(args, "end_x");
  int end_y = ArgInt(args, "end_y");
  std::string easing = TrimLower(ArgString(args, "easing", "smoothstep"));
  if (easing.empty())
    easing = "smoothstep";
  bool create_missing_cels = ArgBool(args, "create_missing_cels");
  int source_frame_index = 0;
  bool has_source =
      HasIntArg(args, "source_frame_index", &source_frame_index);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (!IsValidEasing(easing))
    return Err(
        "Unsupported easing (linear, ease_in, ease_out, ease_in_out, "
        "smoothstep)");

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
      "local start_idx = " + std::to_string(start_frame) + "\n"
      "local end_idx = " + std::to_string(end_frame) + "\n"
      "if start_idx < 1 or end_idx > #spr.frames or start_idx > end_idx then\n"
      "    print(\"ERROR:Frame range out of bounds\") return\n"
      "end\n"
      "\n"
      "local function ease(t)\n"
      "    local mode = \"" + easing + "\"\n"
      "    if mode == \"linear\" then return t end\n"
      "    if mode == \"ease_in\" then return t * t end\n"
      "    if mode == \"ease_out\" then return 1 - (1 - t) * (1 - t) end\n"
      "    if mode == \"ease_in_out\" then\n"
      "        if t < 0.5 then return 2 * t * t end\n"
      "        local u = -2 * t + 2\n"
      "        return 1 - (u * u) / 2\n"
      "    end\n"
      "    return t * t * (3 - 2 * t)\n"
      "end\n"
      "\n"
      "local span = end_idx - start_idx\n"
      "app.transaction(function()\n"
      "    for fi = start_idx, end_idx do\n"
      "        local t = 0\n"
      "        if span > 0 then\n"
      "            t = (fi - start_idx) / span\n"
      "        end\n"
      "        local e = ease(t)\n"
      "        local x = math.floor(" + std::to_string(start_x) + " + (" +
      std::to_string(end_x) + " - " + std::to_string(start_x) +
      ") * e + 0.5)\n"
      "        local y = math.floor(" + std::to_string(start_y) + " + (" +
      std::to_string(end_y) + " - " + std::to_string(start_y) +
      ") * e + 0.5)\n" +
      MakeEnsureCelLua(source_idx,
                       create_missing_cels ? "true" : "false") +
      "        if cel then\n"
      "            cel.position = Point(x, y)\n"
      "        end\n"
      "    end\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Tweened cel positions (" + easing + ") on '" +
                        layer_name + "' frames " +
                        std::to_string(start_frame) + "-" +
                        std::to_string(end_frame) + " in " + filename);
}

ToolResult OscillateCelPositions(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int start_frame = ArgInt(args, "start_frame");
  int end_frame = ArgInt(args, "end_frame");
  int amplitude_x = ArgInt(args, "amplitude_x");
  int amplitude_y = ArgInt(args, "amplitude_y");
  double cycles = ArgDouble(args, "cycles", 1.0);
  double phase_deg = ArgDouble(args, "phase_deg", 0.0);
  bool create_missing_cels = ArgBool(args, "create_missing_cels");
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
      "local start_idx = " + std::to_string(start_frame) + "\n"
      "local end_idx = " + std::to_string(end_frame) + "\n"
      "if start_idx < 1 or end_idx > #spr.frames or start_idx > end_idx then\n"
      "    print(\"ERROR:Frame range out of bounds\") return\n"
      "end\n"
      "\n"
      "local amplitude_x = " + std::to_string(amplitude_x) + "\n"
      "local amplitude_y = " + std::to_string(amplitude_y) + "\n"
      "local cycles = " + std::to_string(cycles) + "\n"
      "local phase = (" + std::to_string(phase_deg) +
      ") * math.pi / 180\n"
      "local span = end_idx - start_idx\n"
      "\n"
      "app.transaction(function()\n"
      "    for fi = start_idx, end_idx do\n"
      "        local t = 0\n"
      "        if span > 0 then\n"
      "            t = (fi - start_idx) / span\n"
      "        end\n"
      "        local angle = 2 * math.pi * cycles * t + phase\n"
      "        local dx = math.floor(amplitude_x * math.sin(angle) + 0.5)\n"
      "        local dy = math.floor(amplitude_y * math.cos(angle) + 0.5)\n"
      "\n" +
      MakeEnsureCelLua(source_idx,
                       create_missing_cels ? "true" : "false") +
      "        if cel then\n"
      "            local pos = cel.position\n"
      "            cel.position = Point(pos.x + dx, pos.y + dy)\n"
      "        end\n"
      "    end\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Oscillated cel positions on '" + layer_name +
                        "' frames " + std::to_string(start_frame) + "-" +
                        std::to_string(end_frame) + " in " + filename);
}

ToolResult TweenCelOpacityEased(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int start_frame = ArgInt(args, "start_frame");
  int end_frame = ArgInt(args, "end_frame");
  int start_opacity = ArgInt(args, "start_opacity");
  int end_opacity = ArgInt(args, "end_opacity");
  std::string easing = TrimLower(ArgString(args, "easing", "smoothstep"));
  if (easing.empty())
    easing = "smoothstep";
  bool create_missing_cels = ArgBool(args, "create_missing_cels");
  int source_frame_index = 0;
  bool has_source =
      HasIntArg(args, "source_frame_index", &source_frame_index);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (start_opacity < 0 || start_opacity > 255 || end_opacity < 0 ||
      end_opacity > 255)
    return Err("Opacity must be between 0 and 255");
  if (!IsValidEasing(easing))
    return Err(
        "Unsupported easing (linear, ease_in, ease_out, ease_in_out, "
        "smoothstep)");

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
      "local start_idx = " + std::to_string(start_frame) + "\n"
      "local end_idx = " + std::to_string(end_frame) + "\n"
      "if start_idx < 1 or end_idx > #spr.frames or start_idx > end_idx then\n"
      "    print(\"ERROR:Frame range out of bounds\") return\n"
      "end\n"
      "\n"
      "local function ease(t)\n"
      "    local mode = \"" + easing + "\"\n"
      "    if mode == \"linear\" then return t end\n"
      "    if mode == \"ease_in\" then return t * t end\n"
      "    if mode == \"ease_out\" then return 1 - (1 - t) * (1 - t) end\n"
      "    if mode == \"ease_in_out\" then\n"
      "        if t < 0.5 then return 2 * t * t end\n"
      "        local u = -2 * t + 2\n"
      "        return 1 - (u * u) / 2\n"
      "    end\n"
      "    return t * t * (3 - 2 * t)\n"
      "end\n"
      "\n"
      "local span = end_idx - start_idx\n"
      "app.transaction(function()\n"
      "    for fi = start_idx, end_idx do\n"
      "        local t = 0\n"
      "        if span > 0 then\n"
      "            t = (fi - start_idx) / span\n"
      "        end\n"
      "        local e = ease(t)\n"
      "        local op = math.floor(" + std::to_string(start_opacity) +
      " + (" + std::to_string(end_opacity) + " - " +
      std::to_string(start_opacity) + ") * e + 0.5)\n"
      "        if op < 0 then op = 0 end\n"
      "        if op > 255 then op = 255 end\n" +
      MakeEnsureCelLua(source_idx,
                       create_missing_cels ? "true" : "false") +
      "        if cel then\n"
      "            cel.opacity = op\n"
      "        end\n"
      "    end\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Tweened cel opacity (" + easing + ") on '" +
                        layer_name + "' frames " +
                        std::to_string(start_frame) + "-" +
                        std::to_string(end_frame) + " in " + filename);
}

ToolResult TweenCelScaleEased(const json11::Json& args) {
  std::string filename = ArgString(args, "filename");
  std::string layer_name = ArgString(args, "layer_name");
  int start_frame = ArgInt(args, "start_frame");
  int end_frame = ArgInt(args, "end_frame");
  double start_scale = ArgDouble(args, "start_scale");
  double end_scale = ArgDouble(args, "end_scale");
  std::string easing = TrimLower(ArgString(args, "easing", "smoothstep"));
  if (easing.empty())
    easing = "smoothstep";
  std::string anchor = TrimLower(ArgString(args, "anchor", "center"));
  if (anchor.empty())
    anchor = "center";
  bool replace = ArgBool(args, "replace", true);
  bool create_missing_cels = ArgBool(args, "create_missing_cels", true);
  int source_frame_index = 0;
  bool has_source =
      HasIntArg(args, "source_frame_index", &source_frame_index);
  ToolResult pre = RequireFile(filename);
  if (pre.is_error)
    return pre;
  if (start_scale <= 0 || end_scale <= 0)
    return Err("Scale must be > 0");
  if (!IsValidEasing(easing))
    return Err(
        "Unsupported easing (linear, ease_in, ease_out, ease_in_out, "
        "smoothstep)");
  if (anchor != "center" && anchor != "topleft")
    return Err("Unsupported anchor (center, topleft)");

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
      "local start_idx = " + std::to_string(start_frame) + "\n"
      "local end_idx = " + std::to_string(end_frame) + "\n"
      "if start_idx < 1 or end_idx > #spr.frames or start_idx > end_idx then\n"
      "    print(\"ERROR:Frame range out of bounds\") return\n"
      "end\n"
      "\n"
      "local source_frame = " + source_idx + "\n"
      "if source_frame == nil then\n"
      "    source_frame = start_idx\n"
      "end\n"
      "if source_frame < 1 or source_frame > #spr.frames then\n"
      "    print(\"ERROR:Source frame out of range\") return\n"
      "end\n"
      "\n"
      "local source_cel = target_layer:cel(spr.frames[source_frame])\n"
      "if not source_cel then\n"
      "    print(\"ERROR:Source cel not found\") return\n"
      "end\n"
      "\n"
      "local base_img = source_cel.image:clone()\n"
      "local base_w = base_img.width\n"
      "local base_h = base_img.height\n"
      "local base_pos = source_cel.position\n"
      "\n"
      "local function ease(t)\n"
      "    local mode = \"" + easing + "\"\n"
      "    if mode == \"linear\" then return t end\n"
      "    if mode == \"ease_in\" then return t * t end\n"
      "    if mode == \"ease_out\" then return 1 - (1 - t) * (1 - t) end\n"
      "    if mode == \"ease_in_out\" then\n"
      "        if t < 0.5 then return 2 * t * t end\n"
      "        local u = -2 * t + 2\n"
      "        return 1 - (u * u) / 2\n"
      "    end\n"
      "    return t * t * (3 - 2 * t)\n"
      "end\n"
      "\n"
      "local span = end_idx - start_idx\n"
      "app.transaction(function()\n"
      "    for fi = start_idx, end_idx do\n"
      "        local t = 0\n"
      "        if span > 0 then\n"
      "            t = (fi - start_idx) / span\n"
      "        end\n"
      "        local e = ease(t)\n"
      "        local scale = " + std::to_string(start_scale) + " + (" +
      std::to_string(end_scale) + " - " + std::to_string(start_scale) +
      ") * e\n"
      "        local new_w = math.max(1, math.floor(base_w * scale + 0.5))\n"
      "        local new_h = math.max(1, math.floor(base_h * scale + 0.5))\n"
      "\n"
      "        local dst_frame = spr.frames[fi]\n"
      "        local dst_cel = target_layer:cel(dst_frame)\n"
      "        if dst_cel and " + std::string(replace ? "true" : "false") +
      " then\n"
      "            spr:deleteCel(dst_cel)\n"
      "            dst_cel = nil\n"
      "        end\n"
      "        if not dst_cel and " +
      std::string(create_missing_cels ? "true" : "false") + " then\n"
      "            local img = base_img:clone()\n"
      "            img:resize(new_w, new_h)\n"
      "            local pos_x = base_pos.x\n"
      "            local pos_y = base_pos.y\n"
      "            if \"" + anchor + "\" == \"center\" then\n"
      "                local cx = base_pos.x + base_w / 2\n"
      "                local cy = base_pos.y + base_h / 2\n"
      "                pos_x = math.floor(cx - new_w / 2 + 0.5)\n"
      "                pos_y = math.floor(cy - new_h / 2 + 0.5)\n"
      "            end\n"
      "            dst_cel = spr:newCel(target_layer, dst_frame, img, Point(pos_x, pos_y))\n"
      "        end\n"
      "    end\n"
      "end)\n"
      "\n"
      "spr:saveAs(spr.filename)\n"
      "print(\"OK\")\n";

  return RunChecked(script, filename,
                    "Tweened cel scale (" + easing + ") on '" +
                        layer_name + "' frames " +
                        std::to_string(start_frame) + "-" +
                        std::to_string(end_frame) + " in " + filename);
}

}  // namespace

void RegisterTweenTools(ToolRegistry* registry) {
  registry->Add(
      "tween_cel_positions",
      "Tween cel positions linearly across a frame range.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Layer name")},
                  {"start_frame",
                   SchemaProp("integer", "Starting frame index (1-based)")},
                  {"end_frame",
                   SchemaProp("integer",
                              "Ending frame index (1-based, inclusive)")},
                  {"start_x", SchemaProp("integer", "Starting X position")},
                  {"start_y", SchemaProp("integer", "Starting Y position")},
                  {"end_x", SchemaProp("integer", "Ending X position")},
                  {"end_y", SchemaProp("integer", "Ending Y position")},
                  {"create_missing_cels",
                   SchemaProp("boolean", "Create missing cels during tween")},
                  {"source_frame_index",
                   SchemaProp("integer",
                              "Optional frame to copy the cel image from")}},
                 {"filename", "layer_name", "start_frame", "end_frame",
                  "start_x", "start_y", "end_x", "end_y"}),
      TweenCelPositions);

  registry->Add(
      "tween_cel_positions_eased",
      "Tween cel positions with easing across a frame range.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Layer name")},
                  {"start_frame",
                   SchemaProp("integer", "Starting frame index (1-based)")},
                  {"end_frame",
                   SchemaProp("integer",
                              "Ending frame index (1-based, inclusive)")},
                  {"start_x", SchemaProp("integer", "Starting X position")},
                  {"start_y", SchemaProp("integer", "Starting Y position")},
                  {"end_x", SchemaProp("integer", "Ending X position")},
                  {"end_y", SchemaProp("integer", "Ending Y position")},
                  {"easing",
                   SchemaProp("string",
                              "linear | ease_in | ease_out | ease_in_out | "
                              "smoothstep")},
                  {"create_missing_cels",
                   SchemaProp("boolean", "Create missing cels during tween")},
                  {"source_frame_index",
                   SchemaProp("integer",
                              "Optional frame to copy the cel image from")}},
                 {"filename", "layer_name", "start_frame", "end_frame",
                  "start_x", "start_y", "end_x", "end_y"}),
      TweenCelPositionsEased);

  registry->Add(
      "tween_cel_opacity_eased",
      "Tween cel opacity with easing across a frame range.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Layer name")},
                  {"start_frame",
                   SchemaProp("integer", "Starting frame index (1-based)")},
                  {"end_frame",
                   SchemaProp("integer",
                              "Ending frame index (1-based, inclusive)")},
                  {"start_opacity",
                   SchemaProp("integer", "Starting opacity 0-255")},
                  {"end_opacity",
                   SchemaProp("integer", "Ending opacity 0-255")},
                  {"easing",
                   SchemaProp("string",
                              "linear | ease_in | ease_out | ease_in_out | "
                              "smoothstep")},
                  {"create_missing_cels",
                   SchemaProp("boolean", "Create missing cels during tween")},
                  {"source_frame_index",
                   SchemaProp("integer",
                              "Optional frame to copy the cel image from")}},
                 {"filename", "layer_name", "start_frame", "end_frame",
                  "start_opacity", "end_opacity"}),
      TweenCelOpacityEased);

  registry->Add(
      "tween_cel_scale_eased",
      "Tween cel scale with easing across a frame range.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Layer name")},
                  {"start_frame",
                   SchemaProp("integer", "Starting frame index (1-based)")},
                  {"end_frame",
                   SchemaProp("integer",
                              "Ending frame index (1-based, inclusive)")},
                  {"start_scale",
                   SchemaProp("number", "Starting scale factor (> 0)")},
                  {"end_scale",
                   SchemaProp("number", "Ending scale factor (> 0)")},
                  {"easing",
                   SchemaProp("string",
                              "linear | ease_in | ease_out | ease_in_out | "
                              "smoothstep")},
                  {"anchor",
                   SchemaProp("string", "center | topleft")},
                  {"replace",
                   SchemaProp("boolean", "Replace existing cels")},
                  {"create_missing_cels",
                   SchemaProp("boolean", "Create missing cels during tween")},
                  {"source_frame_index",
                   SchemaProp("integer",
                              "Optional frame to copy the cel image from")}},
                 {"filename", "layer_name", "start_frame", "end_frame",
                  "start_scale", "end_scale"}),
      TweenCelScaleEased);

  registry->Add(
      "oscillate_cel_positions",
      "Oscillate cel positions across a frame range using a sine wave.",
      MakeSchema({{"filename", SchemaProp("string", "Aseprite file")},
                  {"layer_name", SchemaProp("string", "Layer name")},
                  {"start_frame",
                   SchemaProp("integer", "Starting frame index (1-based)")},
                  {"end_frame",
                   SchemaProp("integer",
                              "Ending frame index (1-based, inclusive)")},
                  {"amplitude_x",
                   SchemaProp("integer", "X oscillation amplitude")},
                  {"amplitude_y",
                   SchemaProp("integer", "Y oscillation amplitude")},
                  {"cycles",
                   SchemaProp("number", "Number of sine cycles")},
                  {"phase_deg",
                   SchemaProp("number", "Phase offset in degrees")},
                  {"create_missing_cels",
                   SchemaProp("boolean", "Create missing cels during tween")},
                  {"source_frame_index",
                   SchemaProp("integer",
                              "Optional frame to copy the cel image from")}},
                 {"filename", "layer_name", "start_frame", "end_frame"}),
      OscillateCelPositions);
}

}  // namespace aseprite_mcp
